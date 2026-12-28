#include "daemon.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "yyjson.h"

#include "hypr.h"
#include "daemon_ipc.h"
#include "common_ipc.h"
#include "json.h"
#include "log.h"
#include "policy.h"
#include "power.h"
#include "shell.h"
#include "strutil.h"
#include "supervisor.h"
#include "transcode.h"
#include "watch.h"
#include "xdg.h"

static owed_app_t g_app;
static int g_sigpipe[2];
static int g_sigchld[2];
static int g_lock_fd = -1;

owed_app_t *owed_app_get(void) {
    return &g_app;
}

static bool theme_loop_allowed(const char *loop) {
    owed_app_t *app = &g_app;
    return *loop &&
           owe_loops_should_play(&app->config,
                                 app->hypr && owed_hypr_animations_off(app->hypr),
                                 owed_power_on_battery(app->power)) &&
           strcmp(app->loop_failed, loop) != 0;
}

static bool theme_loop_eligible(void) {
    return theme_loop_allowed(g_app.loop_path);
}

static bool battery_poster_active(void) {
    owed_app_t *app = &g_app;
    if (*app->loop_still && strcmp(app->config.loops_mode, "on") == 0) {
        return false;
    }
    return (app->config.battery_poster ||
            strcmp(app->config.battery_mode, "poster") == 0) &&
           app->power && owed_power_on_battery(app->power) &&
           !app->always_animate;
}

#define MEDIA_READY_TIMEOUT_MS 5000
/* Renderer deaths in a row while one background loads before it counts as
 * failed, so a file that crashes the decoder is not reloaded forever. */
#define RENDER_CRASH_LIMIT 3
#define INTRO_PREPARE_TIMEOUT_MS 3000
#define INTRO_FINISH_TIMEOUT_MS 5000
#define INTRO_FADE_OUT_MS 750
#define INTRO_HANDOFF_RETRY_MS 1000
#define RENDERER_WARM_MS 60000
#define SHUTDOWN_HANDBACK_MS 300
#define SHELL_START_WAIT_MS 20000
/* How long a newly linked still waits for an intro before its theme loop. */
#define THEME_LOOP_DELAY_MS 1500

static void set_source(const char *path, owe_media_kind_t kind);
static void on_renderer_replaced(void);
static owed_file_id_t file_id_from_stat(const struct stat *st);
static owed_file_id_t file_id(const char *path);
#define SHELL_START_RETRY_MS 1000
#define SHELL_RESYNC_RETRY_MS 5000
/* How long an intro held on its first frame waits to be asked to play. */
#define INTRO_HOLD_TIMEOUT_MS 3000

/* How long a prepared login intro waits for the shell to ask for it. The
 * shell starts it once its own QML has loaded, which can trail this daemon by
 * seconds on a slow login; past this the ordinary handoff runs. */
#define LOGIN_INTRO_WAIT_MS 15000

static int64_t monotonic_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

/* Until owed first reaches the shell, the shell may still be starting, as at
 * login. It draws the still on its own once it is up. A renderer fallback would
 * have to suspend it instead, and a suspend sent to a shell that is busy loading
 * can run after owed gave up on it, hiding the wallpaper until the next retry. */
static bool shell_starting(void) {
    return g_app.shell_enabled == -1 && monotonic_ms() < g_app.shell_start_until_ms;
}

/* The background and the file that were loading when the renderer last died,
 * and how many times in a row it died loading them. */
static char g_crash_source[PATH_MAX];
static char g_crash_loaded[PATH_MAX];
static int g_crash_count;
/* The file last sent to the renderer, until it is ready or fails. Set before
 * the send, so a renderer that dies before it answers counts too. */
static char g_load_path[PATH_MAX];
/* A death was counted and its replacement renderer has not come up yet. It
 * may come up after the start wait, through poll_late_renderer. */
static bool g_death_pending;

static void copy_path(char *dst, size_t size, const char *src) {
    size_t len = strlen(src);
    if (len >= size) {
        len = size - 1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static int64_t media_deadline(const char *kind) {
    return monotonic_ms() +
           (strcmp(kind, "still") == 0 ? OWE_STILL_TIMEOUT_MS : MEDIA_READY_TIMEOUT_MS);
}

static int load_if_needed(const char *path, const char *kind) {
    owed_app_t *app = &g_app;
    if (!path || !*path || !kind || !*kind) {
        return -1;
    }
    if (strcmp(app->loaded_path, path) == 0 && strcmp(app->loaded_kind, kind) == 0) {
        return 0;
    }
    copy_path(g_load_path, sizeof(g_load_path), path);
    if (owed_supervisor_load(app->supervisor, path, kind,
                             strcmp(kind, "video") == 0 ? app->transition_from : NULL,
                             app->handoff_pending) != 0) {
        OWE_ERROR("renderer load failed: %s", path);
        /* The renderer keeps its previous media after a rejected load, so
         * loaded_path stays as the last successful media to keep policy in
         * control of what is playing. */
        char *failed = strcmp(kind, "still") == 0 && battery_poster_active() &&
                       strcmp(path, app->source_path) != 0
                           ? app->poster_fail_path : app->fail_path;
        copy_path(failed, sizeof(app->fail_path), app->source_path);
        return -1;
    }
    /* Snapshot the media that already proved it plays. A video whose decode
     * fails later falls back to it. */
    copy_path(app->restore_path, sizeof(app->restore_path), app->last_good_path);
    copy_path(app->restore_kind, sizeof(app->restore_kind), app->last_good_kind);
    app->transition_from[0] = '\0';
    /* The load replaces the held still, so an old release must not start the
     * fade of a new hold. */
    app->transition_release_pending = false;
    copy_path(app->loaded_path, sizeof(app->loaded_path), path);
    copy_path(app->loaded_kind, sizeof(app->loaded_kind), kind);
    app->media_ready = false;
    app->media_pending = true;
    app->media_waited_off = owed_hypr_all_monitors_off(app->hypr);
    app->media_deadline_ms = media_deadline(kind);
    return 0;
}

/* A locked session keeps its video: the renderer draws the wallpaper into the
 * lock feed instead of pausing, and the lock screen shows those frames. */
static int apply_feed_state(void) {
    owed_app_t *app = &g_app;
    bool locked;
    bool want_feed;
    if (!app->supervisor || app->engine != OWE_ENGINE_RENDERER) {
        return 0;
    }
    locked = (app->power && owed_power_locked(app->power)) ||
             (app->hypr && owed_hypr_locked(app->hypr));
    want_feed = locked && owed_policy_allows_feed(app->policy) &&
                strcmp(app->loaded_kind, "video") == 0 &&
                owed_render_is_alive(app->supervisor);
    if (want_feed) {
        if (!app->render_feeding) {
            if (owed_supervisor_feed_start(app->supervisor) != 0) {
                return 0;
            }
            app->render_feeding = 1;
            app->render_paused = 0;
        }
        return 1;
    }
    if (app->render_feeding) {
        owed_supervisor_feed_stop(app->supervisor);
        app->render_feeding = 0;
        app->render_paused = -1;
    }
    return 0;
}

static void apply_playback_state(void) {
    owed_app_t *app = &g_app;
    int want;
    /* A video that loads behind the shell's still plays, so its fade reveals
     * moving frames. A renderer that held its frame for the shell stays paused
     * until it gets this resume. */
    if (!app->supervisor || (app->engine != OWE_ENGINE_RENDERER && !app->handoff_pending)) {
        return;
    }
    if (apply_feed_state()) {
        return;
    }
    want = owed_policy_should_pause(app->policy) ? 1 : 0;
    if (app->render_paused == want) {
        return;
    }
    if (want) {
        if (owed_supervisor_pause(app->supervisor) == 0) {
            app->render_paused = 1;
        }
    } else {
        if (owed_supervisor_resume(app->supervisor) == 0) {
            app->render_paused = 0;
        }
    }
}

const char *owed_app_engine(void) {
    switch (g_app.engine) {
    case OWE_ENGINE_SHELL:
        return "shell";
    case OWE_ENGINE_RENDERER:
        return "renderer";
    default:
        return "none";
    }
}

bool owed_app_renderer_expected(void) {
    return g_app.engine == OWE_ENGINE_RENDERER;
}

static bool need_periodic_tick(void) {
    return (g_app.hypr && owed_hypr_event_fd(g_app.hypr) < 0) ||
           g_app.engine == OWE_ENGINE_RENDERER || g_app.handoff_pending ||
           owed_render_is_alive(g_app.supervisor);
}

void owed_app_refresh_monitors_if_idle(void) {
    if (g_app.hypr && !need_periodic_tick()) {
        owed_hypr_refresh_monitors(g_app.hypr);
    }
}

static void clamp_deadline(int *timeout_ms, int64_t now, int64_t deadline) {
    int64_t left;
    if (deadline <= 0) {
        return;
    }
    left = deadline - now;
    if (left <= 0) {
        *timeout_ms = 0;
        return;
    }
    if (left > INT_MAX) {
        left = INT_MAX;
    }
    if (*timeout_ms < 0 || left < *timeout_ms) {
        *timeout_ms = (int)left;
    }
}

static int daemon_poll_timeout_ms(int64_t now, int64_t tick_ms, bool have_job,
                                  bool have_ipc_clients) {
    int timeout = -1;
    /* No first frame comes while every screen is off. The tick notices when
     * one is back on. */
    bool screens_off = owed_hypr_all_monitors_off(g_app.hypr);
    if ((g_app.intro_active && (g_app.intro_phase == OWE_INTRO_PREPARING ||
                                (!g_app.intro_shown && !g_app.intro_renderer_lost))) ||
        (g_app.handoff_pending && !screens_off) || g_app.transition_release_pending ||
        owed_supervisor_starting(g_app.supervisor)) {
        if (g_app.intro_active && g_app.intro_handoff_retry_at_ms > now &&
            !g_app.handoff_pending && !g_app.transition_release_pending &&
            !owed_supervisor_starting(g_app.supervisor)) {
            clamp_deadline(&timeout, now, g_app.intro_handoff_retry_at_ms);
            return timeout;
        }
        return 5;
    }
    if (have_job || (g_app.media_pending && !screens_off) || g_app.intro_active) {
        return 200;
    }
    if (need_periodic_tick()) {
        clamp_deadline(&timeout, now, tick_ms ? tick_ms + 2000 : now);
    }
    clamp_deadline(&timeout, now, g_app.shell_stop_at_ms);
    clamp_deadline(&timeout, now, g_app.shell_resuspend_at_ms);
    if (g_app.shell_resync ||
        (strcmp(g_app.source_kind, "still") == 0 && g_app.engine != OWE_ENGINE_SHELL)) {
        clamp_deadline(&timeout, now, g_app.shell_retry_at_ms);
    }
    if (g_app.engine != OWE_ENGINE_RENDERER && *g_app.source_kind &&
        strcmp(g_app.source_kind, "still") != 0) {
        clamp_deadline(&timeout, now, g_app.renderer_retry_at_ms);
    }
    clamp_deadline(&timeout, now, g_app.renderer_warm_until_ms);
    if (g_app.login_intro_until_ms > 0 && g_app.engine == OWE_ENGINE_NONE) {
        clamp_deadline(&timeout, now, g_app.login_intro_until_ms);
    }
    if (g_app.shell_enabled == -1 && g_app.shell_start_until_ms > now) {
        clamp_deadline(&timeout, now, g_app.shell_start_until_ms);
    }
    if (*g_app.loop_path && !*g_app.loop_still && !g_app.intro_active &&
        !g_app.login_intro_until_ms && strcmp(g_app.source_kind, "still") == 0 &&
        theme_loop_eligible()) {
        clamp_deadline(&timeout, now, g_app.loop_at_ms);
    }
    if (g_app.power && owed_power_fd_system(g_app.power) < 0) {
        clamp_deadline(&timeout, now, owed_power_retry_at_ms(g_app.power));
    }
    if (have_ipc_clients && (timeout < 0 || timeout > 1000)) {
        timeout = 1000;
    }
    return timeout;
}

/* Let the shell draw the background and release the renderer, so a still
 * costs only the daemon. */
static int switch_to_shell(void) {
    owed_app_t *app = &g_app;
    int64_t now = monotonic_ms();
    bool held = false;
    if (now < app->shell_retry_at_ms) return -1;
    /* The shell call can take seconds, and the renderer parks 2 seconds after
     * it. Hold the current video frame for that time instead of decoding and
     * committing new frames under the shell's still. */
    if (strcmp(app->loaded_kind, "video") == 0 && app->render_paused != 1 && !app->render_feeding &&
        owed_render_is_alive(app->supervisor) && owed_supervisor_pause(app->supervisor) == 0) {
        held = true;
    }
    if (app->shell_enabled != 1 && owed_shell_plugin_set(true) != 0) {
        if (held) owed_supervisor_resume(app->supervisor);
        now = monotonic_ms();
        if (shell_starting()) {
            OWE_INFO("shell not up yet, the still waits for it");
            app->shell_retry_at_ms = now + SHELL_START_RETRY_MS;
            return -1;
        }
        OWE_WARN("shell handoff failed, keeping the renderer for the still");
        app->shell_retry_at_ms =
            now + (now < app->shell_start_until_ms ? SHELL_START_RETRY_MS : 30000);
        return -1;
    }
    app->shell_retry_at_ms = 0;
    app->shell_enabled = 1;
    app->shell_resync = false;
    app->engine = OWE_ENGINE_SHELL;
    /* Nothing replaces a renderer that died before the shell took over. */
    g_death_pending = false;
    app->media_pending = false;
    app->media_ready = true;
    app->render_paused = -1;
    app->render_feeding = 0;
    app->loaded_path[0] = '\0';
    app->loaded_kind[0] = '\0';
    app->restore_path[0] = '\0';
    /* Keep the renderer's identical still alive while Quickshell recreates
     * the background surface. On slower boots that takes more than a second. */
    app->shell_stop_at_ms = monotonic_ms() + 2000;
    return 0;
}

static int ensure_renderer(void) {
    owed_app_t *app = &g_app;
    int64_t now = monotonic_ms();
    int rc;
    if (app->renderer_retry_at_ms && now < app->renderer_retry_at_ms) {
        return -1;
    }
    rc = owed_supervisor_ensure_running(app->supervisor);
    if (rc != 0) {
        /* The main loop clears the retry when a slow renderer gets its socket. */
        if (rc < 0) OWE_ERROR("renderer start failed");
        app->renderer_retry_at_ms = now + 30000;
        return -1;
    }
    app->renderer_retry_at_ms = 0;
    owed_supervisor_fade(app->supervisor, app->config.fade_ms);
    return 0;
}

/* Release the shell only after the renderer has a buffer that can replace it. */
static int activate_renderer(void) {
    owed_app_t *app = &g_app;
    if (!owed_render_is_alive(app->supervisor)) {
        return -1;
    }
    if (app->shell_enabled != 0 && owed_shell_plugin_set(false) != 0) {
        /* A busy shell can run a call after omarchy-shell gave up on it, so
         * the shell may have let go of its still after all. */
        if (app->shell_enabled == 1) app->shell_resync = true;
        /* At login the shell may not be up yet: ask again shortly, as the
         * still path does, rather than leaving the screen black for 30 s. */
        app->renderer_retry_at_ms = monotonic_ms() + (shell_starting() ? SHELL_START_RETRY_MS : 30000);
        if (shell_starting()) OWE_INFO("shell not up yet, the video waits for it");
        return -1;
    }
    app->engine = OWE_ENGINE_RENDERER;
    app->shell_stop_at_ms = 0;
    app->shell_enabled = 0;
    app->shell_resync = false;
    return 0;
}

/* Without a shell still on screen there is nothing to keep, so the renderer
 * takes over at once. Taking over from the shell's still waits for the new
 * media's first frame instead; see owed_app_apply_policy.
 *
 * A still that the shell could not take keeps the renderer even when the
 * shell cannot be suspended either. The renderer draws the same image, so a
 * suspend that runs late reveals that still, not an empty background. The
 * shell keeps its state, and a video suspends it before it plays. */
static int switch_to_renderer(bool still) {
    owed_app_t *app = &g_app;
    if (ensure_renderer() != 0) {
        return -1;
    }
    if (activate_renderer() == 0) {
        return 0;
    }
    if (!still || !owed_render_is_alive(app->supervisor)) {
        return -1;
    }
    OWE_WARN("shell suspend failed, the renderer draws the still anyway");
    app->engine = OWE_ENGINE_RENDERER;
    app->shell_stop_at_ms = 0;
    app->renderer_retry_at_ms = 0;
    return 0;
}

/* The shell keeps its still: stop the renderer that was loading behind it. */
static void cancel_handoff(const char *reason) {
    owed_app_t *app = &g_app;
    if (!app->handoff_pending) {
        return;
    }
    app->handoff_pending = false;
    app->media_pending = false;
    app->loaded_path[0] = '\0';
    app->loaded_kind[0] = '\0';
    if (owed_render_is_alive(app->supervisor)) {
        owed_supervisor_stop(app->supervisor);
    }
    OWE_INFO("renderer handoff cancelled (%s), the shell keeps the still", reason);
}

/* A lost transition-start would leave the held still over the playing video,
 * so the main loop sends it again until the renderer accepts it. */
static void release_held_transition(void) {
    owed_app_t *app = &g_app;
    char reply[1024];
    if (!app->transition_release_pending) {
        return;
    }
    if (app->engine != OWE_ENGINE_RENDERER || !owed_render_is_alive(app->supervisor)) {
        /* No renderer shows the held still any more. A pending release would
         * keep the main loop on its 16 ms poll. */
        app->transition_release_pending = false;
        return;
    }
    if (owed_supervisor_send(app->supervisor, "{\"cmd\":\"transition-start\"}", reply, sizeof(reply)) == 0 &&
        owe_json_ok(reply)) {
        app->transition_release_pending = false;
    }
}

static void clear_prepared_intro(void) {
    if (g_app.intro_prepared) close(g_app.intro_prepared_fd);
    if (g_app.intro_prepared_loop_pinned) close(g_app.intro_prepared_loop_fd);
    g_app.intro_prepared = false;
    g_app.intro_prepared_loop_pinned = false;
    g_app.intro_prepared_loop[0] = '\0';
    memset(&g_app.intro_prepared_loop_stat, 0, sizeof(g_app.intro_prepared_loop_stat));
}

/* The shell draws the current still by itself as it starts, so a login whose
 * intro is prepared needs no handoff of it first: taking the still and giving
 * it back would put two IPC round trips to a shell still building its desktop
 * in front of the intro. The wait ends with the prepared intro, a new
 * background, or the deadline, and the ordinary handoff then runs. */
static bool login_intro_waiting(void) {
    owed_app_t *app = &g_app;
    if (!app->login_intro_until_ms) return false;
    if (app->intro_prepared && app->engine == OWE_ENGINE_NONE &&
        owed_render_is_alive(app->supervisor) &&
        monotonic_ms() < app->login_intro_until_ms) return true;
    app->login_intro_until_ms = 0;
    OWE_INFO("login intro wait over, handing the still to the shell");
    return false;
}

static void process_shell_handoff(void) {
    owed_app_t *app = &g_app;
    if (app->shell_stop_at_ms && monotonic_ms() >= app->shell_stop_at_ms) {
        app->shell_stop_at_ms = 0;
        /* A video chosen before this still's renderer was released is loading
         * behind the shell. Parking that renderer drops the load, the ready
         * timeout fires, and the still stays up. */
        if (!app->handoff_pending && app->engine == OWE_ENGINE_SHELL &&
            owed_render_is_alive(app->supervisor)) {
            char reply[1024];
            if (owed_supervisor_send(app->supervisor, "{\"cmd\":\"park\"}", reply, sizeof(reply)) == 0 &&
                owe_json_ok(reply)) {
                app->renderer_warm_until_ms = monotonic_ms() + RENDERER_WARM_MS;
                OWE_INFO("renderer parked, the shell draws the still");
            } else {
                owed_supervisor_stop(app->supervisor);
            }
        }
    }
    if (app->renderer_warm_until_ms && !app->intro_active &&
        (monotonic_ms() >= app->renderer_warm_until_ms ||
         (app->power && owed_power_locked(app->power)) ||
         (app->hypr && owed_hypr_locked(app->hypr)) ||
         (app->power && owed_power_sleeping(app->power)))) {
        /* A login intro still waiting has nothing else on the renderer. */
        bool login_waiting = app->login_intro_until_ms && app->engine == OWE_ENGINE_NONE;
        app->renderer_warm_until_ms = 0;
        clear_prepared_intro();
        /* A renderer that is loading a video behind the shell's still is not
         * warm any more: the handoff keeps or stops it. */
        if ((app->engine == OWE_ENGINE_SHELL && !app->media_pending) || login_waiting) {
            owed_supervisor_stop(app->supervisor);
        }
    }
}

/* A renderer that was still starting after the start wait is used once its
 * socket appears. When the shell keeps the background and nothing uses the
 * renderer, it gets the warm time of a parked renderer, so it still stops. */
static void poll_late_renderer(void) {
    owed_app_t *app = &g_app;
    if (!owed_supervisor_poll_start(app->supervisor)) {
        return;
    }
    app->renderer_retry_at_ms = 0;
    if (app->engine == OWE_ENGINE_RENDERER) {
        if (g_death_pending) {
            on_renderer_replaced();
        } else {
            owed_app_on_renderer_restarted();
        }
        return;
    }
    owed_app_apply_policy();
    if (app->engine == OWE_ENGINE_SHELL && !app->handoff_pending && !app->intro_active &&
        !app->renderer_warm_until_ms) {
        app->renderer_warm_until_ms = monotonic_ms() + RENDERER_WARM_MS;
    }
}

static bool render_status_doc(yyjson_doc *doc, bool *ready, bool *error, bool *eof,
                              bool *has_transition, bool *transition_busy,
                              bool *transition_done) {
    bool ok = false;
    *ready = false;
    *error = false;
    if (eof) *eof = false;
    if (has_transition) *has_transition = false;
    if (transition_busy) *transition_busy = false;
    if (transition_done) *transition_done = false;
    if (doc) {
        yyjson_val *root = yyjson_doc_get_root(doc);
        yyjson_val *status = yyjson_obj_get(root, "status");
        yyjson_val *ready_val = yyjson_obj_get(root, "ready");
        yyjson_val *error_val = yyjson_obj_get(root, "error");
        if (yyjson_is_str(status) && strcmp(yyjson_get_str(status), "ok") == 0) {
            ok = true;
        }
        if (yyjson_is_bool(ready_val)) {
            *ready = yyjson_get_bool(ready_val);
        }
        if (yyjson_is_str(error_val) && yyjson_get_len(error_val) > 0) {
            *error = true;
        }
        if (eof) *eof = yyjson_get_bool(yyjson_obj_get(root, "eof"));
        if (has_transition) {
            *has_transition = yyjson_get_bool(yyjson_obj_get(root, "has_transition"));
        }
        if (transition_busy) {
            *transition_busy = yyjson_get_bool(yyjson_obj_get(root, "transition_busy"));
        }
        if (transition_done) {
            *transition_done = yyjson_get_bool(yyjson_obj_get(root, "transition_done"));
        }
    }
    return ok;
}

/* Answers every request waiting for the intro's first frame. */
static void answer_intro_shown(bool shown) {
    owed_app_t *app = &g_app;
    for (int i = 0; i < OWE_INTRO_SHOWN_WAITERS; i++) {
        struct owe_ipc_client *c = app->intro_shown_waiters[i];
        app->intro_shown_waiters[i] = NULL;
        if (!c || c->fd < 0 || c->generation != app->intro_shown_generations[i]) continue;
        owe_ipc_client_send(c, shown ? "{\"status\":\"ok\",\"shown\":true}"
                                     : "{\"status\":\"error\",\"message\":\"intro ended before it was shown\"}");
    }
}

/* A playing intro is on screen once every output has swapped a frame since
 * the renderer was given it: a prepared clip was decoded offscreen and reports ready
 * before it was ever shown. One that starts from the still is on screen once
 * that still has faded out over moving video. */
static void check_intro_shown(yyjson_doc *doc) {
    owed_app_t *app = &g_app;
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    yyjson_val *swaps_val = root ? yyjson_obj_get(root, "presented") : NULL;
    double swaps = yyjson_is_num(swaps_val) ? yyjson_get_num(swaps_val) : -1;
    bool shown;
    if (app->intro_shown || app->intro_renderer_lost || app->intro_phase != OWE_INTRO_PLAYING ||
        swaps <= 0) return;
    shown = root && yyjson_get_bool(yyjson_obj_get(root, "ready")) &&
            (!app->intro_from_still ||
             (!yyjson_get_bool(yyjson_obj_get(root, "has_transition")) &&
              yyjson_get_num(yyjson_obj_get(root, "time_pos")) > 0));
    if (!shown) return;
    app->intro_shown = true;
    answer_intro_shown(true);
}

static void intro_finish(const char *error) {
    owed_app_t *app = &g_app;
    bool renderer_owned;
    if (!app->intro_active) {
        return;
    }
    renderer_owned = app->engine == OWE_ENGINE_RENDERER;
    clear_prepared_intro();
    app->intro_active = 0;
    app->intro_release_first = 0;
    app->intro_hold = 0;
    app->intro_hold_until_ms = 0;
    app->intro_phase = OWE_INTRO_IDLE;
    app->intro_deadline_ms = 0;
    app->intro_handoff_retry_at_ms = 0;
    app->intro_handoff_paused = false;
    app->intro_phase_deadline_ms = 0;
    app->intro_path[0] = '\0';
    app->intro_loop_path[0] = '\0';
    app->intro_loop_id = (owed_file_id_t){0};
    snprintf(app->intro_result, sizeof(app->intro_result), "%s", error ? "error" : "ok");
    answer_intro_shown(false);
    if (error) {
        OWE_WARN("intro ended: %s", error);
    } else {
        OWE_INFO("intro finished");
    }
    if (renderer_owned) {
        /* The renderer now holds the matching still. Keep it for the shell's
         * full surface startup window, then release it in process_shell_handoff. */
        app->engine = OWE_ENGINE_NONE;
        owed_app_apply_policy();
    } else if (owed_render_is_alive(app->supervisor)) {
        /* Preparation failed while the shell was still visible. */
        owed_supervisor_stop(app->supervisor);
    }
}

/* Hand off a finished intro straight to its matching theme loop on the active
 * renderer without fading to the still or cycling the shell background. When
 * already_loaded is true, the renderer chained the loop via EDL and is already
 * playing it; otherwise the daemon loads the loop directly on the renderer. */
static void intro_finish_to_loop(bool already_loaded) {
    owed_app_t *app = &g_app;
    char loop[4096];
    owed_file_id_t loop_id;
    bool eligible;
    if (!app->intro_active) {
        return;
    }
    copy_path(loop, sizeof(loop), *app->intro_loop_path ? app->intro_loop_path : app->loop_path);
    loop_id = app->intro_loop_id;
    eligible = theme_loop_eligible() && strcmp(loop, app->loop_path) == 0;
    clear_prepared_intro();
    app->intro_active = 0;
    app->intro_release_first = 0;
    app->intro_hold = 0;
    app->intro_hold_until_ms = 0;
    app->intro_phase = OWE_INTRO_IDLE;
    app->intro_deadline_ms = 0;
    app->intro_handoff_retry_at_ms = 0;
    app->intro_handoff_paused = false;
    app->intro_phase_deadline_ms = 0;
    app->intro_path[0] = '\0';
    app->intro_loop_path[0] = '\0';
    app->intro_loop_id = (owed_file_id_t){0};
    snprintf(app->intro_result, sizeof(app->intro_result), "ok");
    answer_intro_shown(false);
    OWE_INFO("intro finished");
    if (!eligible || app->engine != OWE_ENGINE_RENDERER) {
        if (already_loaded && owed_render_is_alive(app->supervisor)) {
            owed_supervisor_pause(app->supervisor);
        }
        app->engine = OWE_ENGINE_NONE;
        owed_app_apply_policy();
        return;
    }
    copy_path(app->loop_still, sizeof(app->loop_still), app->source_path);
    app->source_generation++;
    app->shell_retry_at_ms = 0;
    app->renderer_retry_at_ms = 0;
    copy_path(app->source_path, sizeof(app->source_path), loop);
    snprintf(app->source_kind, sizeof(app->source_kind), "video");
    app->source_id = already_loaded ? loop_id : file_id(loop);
    app->transition_from[0] = '\0';
    app->transition_release_pending = false;
    app->fail_path[0] = '\0';
    g_crash_count = 0;
    g_load_path[0] = '\0';
    app->poster_fail_path[0] = '\0';
    if (already_loaded) {
        copy_path(app->loaded_path, sizeof(app->loaded_path), loop);
        snprintf(app->loaded_kind, sizeof(app->loaded_kind), "video");
        copy_path(app->last_good_path, sizeof(app->last_good_path), loop);
        snprintf(app->last_good_kind, sizeof(app->last_good_kind), "video");
        app->media_pending = false;
        app->media_ready = true;
        app->media_waited_off = false;
        app->render_paused = 0;
        app->render_feeding = 0;
    } else {
        app->loaded_path[0] = '\0';
        app->loaded_kind[0] = '\0';
        app->media_pending = false;
        app->media_ready = false;
        app->render_paused = -1;
        app->render_feeding = 0;
    }
    OWE_INFO("theme loop: %s", loop);
    owed_policy_recompute(app->policy);
    owed_app_apply_policy();
}

/* A renderer that has presented a frame keeps it on screen until it draws the
 * next one. One whose status cannot be read counts as on screen. */
static bool renderer_on_screen(void) {
    owed_app_t *app = &g_app;
    char reply[8192] = "";
    yyjson_doc *doc;
    yyjson_val *swaps;
    bool shown = true;
    if (!owed_render_is_alive(app->supervisor)) {
        return false;
    }
    if (owed_supervisor_send(app->supervisor, "{\"cmd\":\"status\"}", reply, sizeof(reply)) != 0 ||
        !(doc = yyjson_read(reply, strlen(reply), 0))) {
        return true;
    }
    swaps = yyjson_obj_get(yyjson_doc_get_root(doc), "swaps");
    if (yyjson_is_num(swaps)) {
        shown = yyjson_get_num(swaps) > 0;
    }
    yyjson_doc_free(doc);
    return shown;
}

static ssize_t pread_full(int fd, char *buf, size_t len, off_t offset) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = pread(fd, buf + done, len - done, offset + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) break;
        done += (size_t)n;
    }
    return (ssize_t)done;
}

/* Staging can rename or copy the selected file. Retain its descriptor and
 * compare bytes so only that decoded clip can be reused, even after a rename. */
static bool prepared_intro_matches(const char *path) {
    struct stat saved, candidate;
    char a[8192], b[8192];
    off_t offset = 0;
    int fd;
    bool matches = false;
    if (!g_app.intro_prepared || !owed_render_is_alive(g_app.supervisor) ||
        fstat(g_app.intro_prepared_fd, &saved) != 0 ||
        saved.st_dev != g_app.intro_prepared_dev || saved.st_ino != g_app.intro_prepared_ino ||
        saved.st_size != g_app.intro_prepared_size ||
        saved.st_mtim.tv_sec != g_app.intro_prepared_mtime.tv_sec ||
        saved.st_mtim.tv_nsec != g_app.intro_prepared_mtime.tv_nsec ||
        saved.st_ctim.tv_sec != g_app.intro_prepared_ctime.tv_sec ||
        saved.st_ctim.tv_nsec != g_app.intro_prepared_ctime.tv_nsec) return false;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    if (fstat(fd, &candidate) != 0 || candidate.st_size != saved.st_size) goto done;
    if (candidate.st_dev == saved.st_dev && candidate.st_ino == saved.st_ino) {
        matches = true;
        goto done;
    }
    while (offset < saved.st_size) {
        off_t remain = saved.st_size - offset;
        size_t chunk = remain > (off_t)sizeof(a) ? sizeof(a) : (size_t)remain;
        ssize_t count = pread_full(g_app.intro_prepared_fd, a, chunk, offset);
        if (count != (ssize_t)chunk || pread_full(fd, b, chunk, offset) != count ||
            memcmp(a, b, chunk)) goto done;
        offset += count;
    }
    matches = true;
done:
    close(fd);
    return matches;
}

static int warm_renderer(bool startup) {
    owed_app_t *app = &g_app;
    if (!startup) owed_app_refresh_monitors_if_idle();
    if (!app->supervisor || app->intro_active ||
        (startup ? app->engine != OWE_ENGINE_NONE :
                   (app->engine != OWE_ENGINE_SHELL || app->shell_enabled != 1)) ||
        (app->power && (owed_power_locked(app->power) || owed_power_sleeping(app->power))) ||
        (app->hypr && owed_hypr_locked(app->hypr))) return -1;
    if (ensure_renderer() != 0) return -1;
    app->renderer_warm_until_ms = monotonic_ms() + RENDERER_WARM_MS;
    return 0;
}

int owed_app_warm_renderer(void) {
    return warm_renderer(false);
}

static int prepare_intro_for(const char *path, bool startup, const char *loop_path) {
    struct stat st;
    struct stat loop_st;
    char reply[1024], fd_path[128], loop_fd_path[128], *quoted, *next = NULL, *line = NULL;
    const char *want_loop = loop_path ? loop_path : "";
    const char *next_arg = want_loop;
    int fd, loop_fd = -1, rc = -1;
    memset(&loop_st, 0, sizeof(loop_st));
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) goto done;
    if (warm_renderer(startup) != 0) goto done;
    if (prepared_intro_matches(path) && strcmp(g_app.intro_prepared_loop, want_loop) == 0) {
        close(fd);
        return 0;
    }
    /* The staged directory can move while the decoder starts. Keep both
     * opened inodes available until the intro has produced its first frame. */
    snprintf(fd_path, sizeof(fd_path), "/proc/%ld/fd/%d", (long)getpid(), fd);
    if (*want_loop && !startup) {
        loop_fd = open(want_loop, O_RDONLY | O_CLOEXEC);
        if (loop_fd >= 0) {
            if (fstat(loop_fd, &loop_st) == 0 && S_ISREG(loop_st.st_mode)) {
                snprintf(loop_fd_path, sizeof(loop_fd_path), "/proc/%ld/fd/%d",
                         (long)getpid(), loop_fd);
                next_arg = loop_fd_path;
            } else {
                close(loop_fd);
                loop_fd = -1;
                memset(&loop_st, 0, sizeof(loop_st));
            }
        }
    } else if (*want_loop && stat(want_loop, &loop_st) != 0) {
        memset(&loop_st, 0, sizeof(loop_st));
    }
    quoted = owe_json_quote(fd_path);
    next = *next_arg ? owe_json_quote(next_arg) : NULL;
    if (quoted && (!*next_arg || next) &&
        asprintf(&line,
                 "{\"cmd\":\"load\",\"kind\":\"video\",\"prepare\":true,\"mute\":true,\"path\":%s%s%s}",
                 quoted, next ? ",\"next\":" : "", next ? next : "") >= 0 &&
        owed_supervisor_send(g_app.supervisor, line, reply, sizeof(reply)) == 0 && owe_json_ok(reply)) {
        clear_prepared_intro();
        g_app.intro_prepared = true;
        g_app.intro_prepared_fd = fd;
        g_app.intro_prepared_dev = st.st_dev;
        g_app.intro_prepared_ino = st.st_ino;
        g_app.intro_prepared_size = st.st_size;
        g_app.intro_prepared_mtime = st.st_mtim;
        g_app.intro_prepared_ctime = st.st_ctim;
        copy_path(g_app.intro_prepared_loop, sizeof(g_app.intro_prepared_loop), want_loop);
        g_app.intro_prepared_loop_stat = loop_st;
        if (loop_fd >= 0) {
            g_app.intro_prepared_loop_pinned = true;
            g_app.intro_prepared_loop_fd = loop_fd;
        }
        g_app.shell_stop_at_ms = 0;
        rc = 0;
    } else {
        clear_prepared_intro();
    }
    free(quoted);
    free(next);
    free(line);
done:
    if (rc != 0) {
        close(fd);
        if (loop_fd >= 0) close(loop_fd);
    }
    return rc;
}

/* A theme switch prepares its intro from the theme it is staging, while
 * loop_path still belongs to the theme on screen. The intro's own loop sits
 * beside it: intros/<name>.<ext> goes with loops/<name>.mp4. */
static bool staged_loop_for(const char *intro, char *buf, size_t len) {
    static const char dir[] = "/intros/";
    const size_t dir_len = sizeof(dir) - 1;
    const char *name = strrchr(intro, '/');
    char still[4096];
    if (!name || (size_t)(name + 1 - intro) < dir_len ||
        memcmp(name + 1 - dir_len, dir, dir_len) != 0) return false;
    if (snprintf(still, sizeof(still), "%.*s/%s", (int)(name + 1 - dir_len - intro), intro,
                 name + 1) >= (int)sizeof(still) ||
        owe_theme_loop_for(still, buf, len) != 0) buf[0] = '\0';
    return true;
}

static int prepare_intro(const char *path, bool startup) {
    char loop[4096] = "";
    if (!staged_loop_for(path, loop, sizeof(loop))) {
        copy_path(loop, sizeof(loop), g_app.loop_path);
    }
    if (!theme_loop_allowed(loop)) loop[0] = '\0';
    return prepare_intro_for(path, startup, loop);
}

/* The prepared loop under the name it has now: the theme switch renames the
 * staged theme once its intro is prepared. */
static bool prepared_loop_moved_to(const char *loop) {
    const struct stat *saved = &g_app.intro_prepared_loop_stat;
    struct stat st;
    return *loop && *g_app.intro_prepared_loop && saved->st_ino && stat(loop, &st) == 0 &&
           st.st_dev == saved->st_dev && st.st_ino == saved->st_ino && st.st_size == saved->st_size &&
           st.st_mtim.tv_sec == saved->st_mtim.tv_sec && st.st_mtim.tv_nsec == saved->st_mtim.tv_nsec;
}

int owed_app_prepare_intro(const char *path) {
    return prepare_intro(path, false);
}

int owed_app_start_intro(const char *path, bool from_still, bool hold) {
    owed_app_t *app = &g_app;
    char reply[8192] = "";
    char *quoted = NULL;
    char *from = NULL;
    char *next = NULL;
    char *line = NULL;
    int rc;
    bool prepared;
    bool login;
    bool shell_has_still;
    bool loop_moved;
    const char *want_loop;
    if (!path || !*path || !app->supervisor || app->intro_active) {
        return -1;
    }
    owed_app_refresh_monitors_if_idle();
    /* A waiting login intro is answered once, played or not. */
    login = login_intro_waiting();
    shell_has_still = (app->engine == OWE_ENGINE_SHELL && app->shell_enabled == 1) || login;
    app->login_intro_until_ms = 0;
    /* An intro plays from the still its theme loop stands in for; the loop
     * resumes once the intro ends. */
    if (*app->loop_still) {
        copy_path(app->source_path, sizeof(app->source_path), app->loop_still);
        snprintf(app->source_kind, sizeof(app->source_kind), "still");
        app->source_id = app->link_id;
        app->loop_still[0] = '\0';
        /* A loop still loading behind the shell would time out mid-intro. */
        cancel_handoff("an intro takes over from the theme loop");
        app->media_pending = false;
    }
    /* A one-shot intro pairs with a still background. A video or GIF already
     * owns the renderer and needs no intro. */
    if (strcmp(app->source_kind, "still") != 0) {
        return -1;
    }
    if ((app->power && owed_power_locked(app->power)) ||
        (app->hypr && owed_hypr_locked(app->hypr)) ||
        (app->power && owed_power_sleeping(app->power)) ||
        (app->hypr && owed_hypr_any_fullscreen(app->hypr)) ||
        (app->hypr && owed_hypr_screensaver(app->hypr))) {
        return -1;
    }
    want_loop = theme_loop_eligible() ? app->loop_path : "";
    loop_moved = !login && strcmp(app->intro_prepared_loop, want_loop) != 0 &&
                 prepared_loop_moved_to(want_loop);
    prepared = !from_still && shell_has_still && prepared_intro_matches(path) &&
               (loop_moved || strcmp(app->intro_prepared_loop, want_loop) == 0);
    /* Starting on the first frame relies on a renderer surface that is still
     * unmapped. A renderer already on screen, such as one that kept the still
     * when the shell could not take it back, would clear that still to black
     * first. Recreate it when the shell already covers it; otherwise the
     * intro must start from its still. */
    if (!prepared && !from_still && renderer_on_screen()) {
        if (shell_has_still) {
            /* The shell covers the old renderer. Recreate its unmapped
             * surfaces so first-frame mode does not prepare the target still. */
            owed_supervisor_stop(app->supervisor);
        } else {
            from_still = true;
        }
    }
    /* A shell handoff that failed at startup holds off renderer starts for a
     * while. A renderer that is already running can still play the intro. */
    if (!owed_render_is_alive(app->supervisor) && ensure_renderer() != 0) {
        return -1;
    }
    if (prepared && login) {
        /* owed_app_poll_intro releases the shell first, then starts it. */
    } else if (prepared) {
        bool send_next = *want_loop && (loop_moved || app->intro_prepared_loop_pinned);
        next = send_next ? owe_json_quote(want_loop) : NULL;
        if ((send_next && !next) ||
            asprintf(&line, "{\"cmd\":\"intro-start\"%s%s}", next ? ",\"next\":" : "",
                     next ? next : "") < 0) {
            line = NULL;
            goto fail;
        }
        free(next);
        next = NULL;
    } else {
        quoted = owe_json_quote(path);
        from = owe_json_quote(app->source_path);
        next = *want_loop ? owe_json_quote(want_loop) : NULL;
        if (!quoted || !from || (*want_loop && !next)) {
            goto fail;
        }
        /* Starting on the first frame there is no outgoing still to prepare, so a new
         * renderer surface stays unmapped until the intro's first frame. */
        if (asprintf(&line, "{\"cmd\":\"load\",\"path\":%s,\"kind\":\"video\","
                            "\"once\":true,\"mute\":true%s%s%s%s}", quoted,
                     from_still ? ",\"from\":" : "", from_still ? from : "",
                     next ? ",\"next\":" : "", next ? next : "") < 0) {
            goto fail;
        }
        free(quoted);
        quoted = NULL;
        free(from);
        from = NULL;
        free(next);
        next = NULL;
    }
    owed_file_id_t loop_id = {0};
    if (*want_loop) {
        if (prepared && app->intro_prepared_loop_stat.st_ino) {
            struct stat st;
            if (stat(want_loop, &st) == 0 &&
                st.st_dev == app->intro_prepared_loop_stat.st_dev &&
                st.st_ino == app->intro_prepared_loop_stat.st_ino &&
                st.st_size == app->intro_prepared_loop_stat.st_size &&
                st.st_mtim.tv_sec == app->intro_prepared_loop_stat.st_mtim.tv_sec &&
                st.st_mtim.tv_nsec == app->intro_prepared_loop_stat.st_mtim.tv_nsec) {
                /* A staged rename updates ctime without replacing the file. */
                loop_id = file_id_from_stat(&st);
            } else {
                loop_id = file_id_from_stat(&app->intro_prepared_loop_stat);
            }
        } else {
            loop_id = file_id(want_loop);
        }
    }
    if (!prepared) clear_prepared_intro();
    if (line) {
        rc = owed_supervisor_send(app->supervisor, line, reply, sizeof(reply));
        free(line);
        line = NULL;
        if (rc != 0 || !owe_json_ok(reply)) {
            OWE_ERROR("intro load rejected: %s", reply);
            goto fail;
        }
    }
    app->intro_active = 1;
    app->intro_release_first = prepared && login;
    /* Only a login intro released first can wait on its first frame: anything
     * else is already moving by the time it shows. */
    app->intro_hold = hold && prepared && login;
    app->intro_hold_until_ms = 0;
    app->intro_phase = OWE_INTRO_PREPARING;
    app->intro_shown = false;
    app->intro_renderer_lost = false;
    app->intro_from_still = from_still;
    {
        struct stat st;
        bool known = stat(app->source_path, &st) == 0;
        app->intro_still_dev = known ? st.st_dev : 0;
        app->intro_still_ino = known ? st.st_ino : 0;
    }
    snprintf(app->intro_path, sizeof(app->intro_path), "%s", path);
    copy_path(app->intro_loop_path, sizeof(app->intro_loop_path), want_loop);
    app->intro_loop_id = loop_id;
    snprintf(app->intro_result, sizeof(app->intro_result), "running");
    app->intro_deadline_ms = monotonic_ms() + 30000;
    app->intro_handoff_retry_at_ms = 0;
    app->intro_handoff_paused = false;
    app->intro_phase_deadline_ms = monotonic_ms() + INTRO_PREPARE_TIMEOUT_MS;
    app->shell_stop_at_ms = 0;
    OWE_INFO("intro preparing: %s", path);
    return 0;
fail:
    clear_prepared_intro();
    free(quoted);
    free(from);
    free(next);
    free(line);
    if (app->engine != OWE_ENGINE_RENDERER && owed_render_is_alive(app->supervisor)) {
        owed_supervisor_stop(app->supervisor);
    }
    return -1;
}

/* Plays an intro held on its first frame: 0 when it plays or will once the
 * shell lets go, 1 when nothing is held, -1 when the renderer refused. */
int owed_app_play_intro(void) {
    owed_app_t *app = &g_app;
    char reply[8192];
    if (!app->intro_active || !app->intro_hold) return 1;
    if (app->intro_release_first) {
        /* Not shown yet: start it as soon as the shell has let go. */
        app->intro_hold = 0;
        return 0;
    }
    app->intro_hold = 0;
    app->intro_hold_until_ms = 0;
    if (owed_supervisor_send(app->supervisor, "{\"cmd\":\"intro-start\"}", reply, sizeof(reply)) != 0 ||
        !owe_json_ok(reply)) {
        intro_finish("intro start failed");
        return -1;
    }
    OWE_INFO("intro playing: %s", app->intro_path);
    return 0;
}

static int intro_begin_finish(void) {
    owed_app_t *app = &g_app;
    char reply[8192] = "";
    char *quoted = owe_json_quote(app->source_path);
    char *line = NULL;
    int rc = -1;
    if (quoted && asprintf(&line, "{\"cmd\":\"intro-finish\",\"path\":%s,\"ms\":%d}",
                           quoted, INTRO_FADE_OUT_MS) >= 0 &&
        owed_supervisor_send(app->supervisor, line, reply, sizeof(reply)) == 0 &&
        owe_json_ok(reply)) {
        app->intro_phase = OWE_INTRO_FINISHING;
        app->intro_phase_deadline_ms = monotonic_ms() + INTRO_FINISH_TIMEOUT_MS;
        OWE_INFO("intro fading to still: %s", app->source_path);
        rc = 0;
    }
    free(quoted);
    free(line);
    return rc;
}

/* A shell still loading at login, or busy applying a theme, can miss the
 * release. The intro stays pending and asks again until its deadline rather
 * than ending on the first refusal. */
static void intro_handoff_wait(void) {
    owed_app_t *app = &g_app;
    if (!app->intro_handoff_retry_at_ms) OWE_INFO("intro waits for the shell to release its still");
    app->intro_handoff_retry_at_ms = monotonic_ms() + INTRO_HANDOFF_RETRY_MS;
}

/* A clip that already plays behind the shell's still holds its frame while
 * the shell is asked to let go, since a busy shell can take longer to answer
 * than the clip runs. It is hidden until then, so the pause never shows. */
static void intro_handoff_hold(void) {
    owed_app_t *app = &g_app;
    if (!app->intro_hold && !app->intro_handoff_paused &&
        owed_supervisor_send(app->supervisor, "{\"cmd\":\"pause\"}", NULL, 0) == 0) {
        app->intro_handoff_paused = true;
    }
}

static void intro_handoff_done(void) {
    owed_app_t *app = &g_app;
    app->intro_handoff_retry_at_ms = 0;
    if (app->intro_handoff_paused) {
        app->intro_handoff_paused = false;
        owed_supervisor_send(app->supervisor, "{\"cmd\":\"resume\"}", NULL, 0);
    }
}

void owed_app_poll_intro(void) {
    owed_app_t *app = &g_app;
    char reply[8192];
    bool ready = false;
    bool error = false;
    bool eof = false;
    bool has_transition = false;
    bool transition_busy = false;
    bool transition_done = false;
    int64_t now;
    if (!app->intro_active) {
        return;
    }
    if (!owed_render_is_alive(app->supervisor)) {
        intro_finish("renderer stopped");
        return;
    }
    now = monotonic_ms();
    if (now >= app->intro_deadline_ms) {
        intro_finish(app->intro_handoff_retry_at_ms ? "renderer handoff failed" : "intro timed out");
        return;
    }
    if ((app->power && owed_power_locked(app->power)) ||
        (app->hypr && owed_hypr_locked(app->hypr)) ||
        (app->power && owed_power_sleeping(app->power)) ||
        (app->hypr && owed_hypr_any_fullscreen(app->hypr)) ||
        (app->hypr && owed_hypr_screensaver(app->hypr))) {
        intro_finish("intro interrupted");
        return;
    }
    if (now < app->intro_handoff_retry_at_ms) {
        return;
    }
    if (app->intro_release_first) {
        if (!app->intro_hold) {
            /* At login the shell's cover hides the desktop until the intro
             * moves, so the shell can let go of its still before the first frame.
             * The clip then starts once the shell is free to reveal it, rather
             * than playing its opening under the cover while the shell is busy. */
            if (activate_renderer() != 0) {
                intro_handoff_wait();
                return;
            }
            intro_handoff_done();
        }
        /* A held login intro stays paused on frame 1 until intro-play, so it
         * can draw frame 1 immediately in parallel with shell startup without
         * losing opening frames behind the cover. */
        app->intro_release_first = 0;
        {
            bool send_next = *app->intro_loop_path && app->intro_prepared_loop_pinned;
            char *next = send_next ? owe_json_quote(app->intro_loop_path) : NULL;
            char *cmd = NULL;
            int send_rc = -1;
            if ((!send_next || next) &&
                asprintf(&cmd, "{\"cmd\":\"%s\"%s%s}",
                         app->intro_hold ? "intro-hold" : "intro-start",
                         next ? ",\"next\":" : "", next ? next : "") >= 0) {
                send_rc = owed_supervisor_send(app->supervisor, cmd, reply, sizeof(reply));
            }
            free(next);
            free(cmd);
            if (send_rc != 0 || !owe_json_ok(reply)) {
                intro_finish("intro start failed");
                return;
            }
        }
        app->intro_phase_deadline_ms = monotonic_ms() + INTRO_PREPARE_TIMEOUT_MS;
        return;
    }
    if (owed_supervisor_send(app->supervisor, "{\"cmd\":\"status\"}", reply,
                             sizeof(reply)) != 0) {
        intro_finish("renderer unreachable");
        return;
    }
    yyjson_doc *status_doc = yyjson_read(reply, strlen(reply), 0);
    if (!render_status_doc(status_doc, &ready, &error, &eof, &has_transition,
                           &transition_busy, &transition_done)) {
        yyjson_doc_free(status_doc);
        return;
    }
    if (error) {
        yyjson_doc_free(status_doc);
        intro_finish("intro decode failed");
        return;
    }
    if (app->intro_phase == OWE_INTRO_PREPARING && !app->intro_from_still) {
        /* The renderer reports ready once it has drawn the intro's first
         * frame, so releasing the shell's layer reveals the intro rather than
         * an empty background. */
        if (ready) {
            clear_prepared_intro();
            intro_handoff_hold();
            if (activate_renderer() != 0) {
                yyjson_doc_free(status_doc);
                intro_handoff_wait();
                return;
            }
            intro_handoff_done();
            app->intro_phase = OWE_INTRO_PLAYING;
            app->intro_phase_deadline_ms = 0;
            check_intro_shown(status_doc);
            if (app->intro_hold) {
                app->intro_hold_until_ms = now + INTRO_HOLD_TIMEOUT_MS;
                OWE_INFO("intro holding its first frame: %s", app->intro_path);
            } else {
                OWE_INFO("intro playing: %s", app->intro_path);
            }
        } else if (now >= app->intro_phase_deadline_ms) {
            intro_finish("intro start timed out");
        }
        yyjson_doc_free(status_doc);
        return;
    }
    if (app->intro_hold && app->intro_hold_until_ms && now >= app->intro_hold_until_ms) {
        yyjson_doc_free(status_doc);
        OWE_WARN("intro held too long, playing it");
        owed_app_play_intro();
        return;
    }
    if (app->intro_phase == OWE_INTRO_PREPARING) {
        yyjson_doc_free(status_doc);
        if (has_transition) {
            intro_handoff_hold();
            if (activate_renderer() != 0) {
                intro_handoff_wait();
                return;
            }
            intro_handoff_done();
            if (owed_supervisor_intro_show(app->supervisor) != 0) {
                intro_finish("intro reveal failed");
                return;
            }
            app->intro_phase = OWE_INTRO_PLAYING;
            app->intro_phase_deadline_ms = 0;
            OWE_INFO("intro playing: %s", app->intro_path);
        } else if (!has_transition && !transition_busy) {
            intro_finish("intro still failed");
        } else if (now >= app->intro_phase_deadline_ms) {
            intro_finish("intro still timed out");
        }
        return;
    }
    check_intro_shown(status_doc);
    {
        yyjson_val *root = status_doc ? yyjson_doc_get_root(status_doc) : NULL;
        bool renderer_intro = root && yyjson_get_bool(yyjson_obj_get(root, "intro"));
        bool next_failed = root && yyjson_get_bool(yyjson_obj_get(root, "next_failed"));
        bool chained_done = app->intro_phase == OWE_INTRO_PLAYING && !renderer_intro &&
                            !app->intro_renderer_lost && *app->intro_loop_path && ready &&
                            root &&
                            yyjson_equals_str(yyjson_obj_get(root, "path"), app->intro_loop_path) &&
                            yyjson_equals_str(yyjson_obj_get(root, "kind"), "video");
        yyjson_doc_free(status_doc);
        if (chained_done) {
            intro_finish_to_loop(true);
            return;
        }
        if (app->intro_phase == OWE_INTRO_PLAYING && eof) {
            if (next_failed && *app->intro_loop_path) {
                copy_path(app->loop_failed, sizeof(app->loop_failed), app->intro_loop_path);
                OWE_WARN("theme loop failed after intro, falling back to still: %s",
                         app->intro_loop_path);
                intro_finish(NULL);
                return;
            }
            if (theme_loop_eligible()) {
                intro_finish_to_loop(false);
                return;
            }
            if (intro_begin_finish() != 0) {
                intro_finish("intro finish transition failed");
            }
            return;
        }
    }
    if (app->intro_phase == OWE_INTRO_FINISHING) {
        if (transition_done) {
            intro_finish(NULL);
        } else if (!has_transition && !transition_busy) {
            intro_finish("intro finish still failed");
        } else if (now >= app->intro_phase_deadline_ms) {
            intro_finish("intro finish timed out");
        }
    }
}

void owed_app_stop_intro(const char *reason) {
    intro_finish(reason);
}

bool owed_app_intro_active(void) {
    return g_app.intro_active != 0;
}

/* A theme switch can put a new file at the background's path, so a refresh
 * rereads the background even when its path is unchanged. A playing intro
 * ends on the still it started from, so only a different file ends it. */
bool owed_app_intro_still_is(const char *path) {
    struct stat st;
    return g_app.intro_active && g_app.intro_still_ino != 0 && path && stat(path, &st) == 0 &&
           st.st_dev == g_app.intro_still_dev && st.st_ino == g_app.intro_still_ino;
}

const char *owed_app_intro_result(void) {
    return g_app.intro_result;
}

/* Answers at once when the intro is already on screen or none is running, and
 * otherwise once its first frame is, or it ends without one. */
void owed_app_wait_intro_shown(struct owe_ipc_client *client) {
    owed_app_t *app = &g_app;
    if (app->intro_active && app->intro_shown && !app->intro_renderer_lost) {
        owe_ipc_client_send(client, "{\"status\":\"ok\",\"shown\":true}");
        return;
    }
    if (!app->intro_active || app->intro_renderer_lost) {
        owe_ipc_client_send(client, "{\"status\":\"error\",\"message\":\"no intro running\"}");
        return;
    }
    for (int i = 0; i < OWE_INTRO_SHOWN_WAITERS; i++) {
        struct owe_ipc_client *c = app->intro_shown_waiters[i];
        if (c && c->fd >= 0 && c->generation == app->intro_shown_generations[i]) continue;
        app->intro_shown_waiters[i] = client;
        app->intro_shown_generations[i] = client->generation;
        return;
    }
    owe_ipc_client_send(client, "{\"status\":\"error\",\"message\":\"too many intro waiters\"}");
}

static void media_failed(void) {
    owed_app_t *app = &g_app;
    app->media_pending = false;
    app->media_ready = false;
    g_load_path[0] = '\0';
    bool poster = strcmp(app->loaded_kind, "still") == 0 && battery_poster_active() &&
                  strcmp(app->loaded_path, app->source_path) != 0;
    copy_path(poster ? app->poster_fail_path : app->fail_path,
              sizeof(app->fail_path), app->source_path);
    if (strcmp(app->loaded_kind, "still") == 0) {
        owed_supervisor_send(app->supervisor, "{\"cmd\":\"cancel-load\"}", NULL, 0);
    }
    OWE_WARN("media did not start: %s", app->source_path);
    if (app->handoff_pending) {
        /* The shell never let go of its still, so nothing needs restoring. */
        cancel_handoff("media did not start");
        return;
    }
    /* process_theme_loop puts a failed theme loop's still back. */
    if (*app->loop_still) {
        return;
    }
    if (*app->restore_path &&
        strcmp(app->restore_path, app->loaded_path) != 0) {
        if (load_if_needed(app->restore_path, app->restore_kind) == 0) {
            OWE_INFO("recovered to %s", app->restore_path);
            apply_playback_state();
        }
    }
}

static bool render_status_matches(yyjson_doc *doc, const owed_app_t *app) {
    yyjson_val *root = yyjson_doc_get_root(doc);
    return yyjson_equals_str(yyjson_obj_get(root, "path"), app->loaded_path) &&
           yyjson_equals_str(yyjson_obj_get(root, "kind"), app->loaded_kind);
}

/* A load reply confirms acceptance. Poll for decode completion before the deadline. */
static void check_media_ready(void) {
    owed_app_t *app = &g_app;
    char reply[OWE_IPC_MAX_LINE];
    bool ready = false;
    bool error = false;
    if ((app->engine != OWE_ENGINE_RENDERER && !app->handoff_pending) || !app->media_pending) {
        return;
    }
    /* The renderer draws nothing while every screen is off, so the wait for
     * its first frame pauses while off and gets a full deadline once a screen
     * comes back on. */
    if (owed_hypr_all_monitors_off(app->hypr)) {
        app->media_waited_off = true;
    } else if (app->media_waited_off) {
        app->media_waited_off = false;
        app->media_deadline_ms = media_deadline(app->loaded_kind);
    } else if (monotonic_ms() >= app->media_deadline_ms) {
        media_failed();
        return;
    }
    if (owed_supervisor_send(app->supervisor, "{\"cmd\":\"status\"}", reply, sizeof(reply)) != 0) {
        return;
    }
    yyjson_doc *doc = yyjson_read(reply, strlen(reply), 0);
    if (!render_status_doc(doc, &ready, &error, NULL, NULL, NULL, NULL)) {
        yyjson_doc_free(doc);
        return;
    }
    if (error) {
        yyjson_doc_free(doc);
        media_failed();
        return;
    }
    if (ready) {
        bool matches = render_status_matches(doc, app);
        yyjson_doc_free(doc);
        if (!matches) return;
        if (app->handoff_pending) {
            /* The first frame is drawn, so releasing the shell's still
             * reveals the new media rather than an empty background. */
            if (activate_renderer() != 0) {
                cancel_handoff("the shell kept its still");
                return;
            }
            app->handoff_pending = false;
            /* The renderer held the outgoing still while the shell covered
             * it. Now the fade is on screen. */
            app->transition_release_pending = true;
            release_held_transition();
            OWE_INFO("engine: renderer");
        }
        app->media_pending = false;
        app->media_ready = true;
        g_crash_count = 0;
        g_load_path[0] = '\0';
        copy_path(app->last_good_path, sizeof(app->last_good_path), app->loaded_path);
        copy_path(app->last_good_kind, sizeof(app->last_good_kind), app->loaded_kind);
        OWE_INFO("media ready: %s", app->loaded_path);
    } else {
        yyjson_doc_free(doc);
    }
}

static char g_last_skip[1024];
/* The current renderer has the list in g_last_skip. */
static bool g_skip_synced;

/* Publish the monitors covered by a fullscreen window. The renderer stops
 * swapping buffers for those outputs, which avoids holding compositor
 * buffers the compositor is not consuming. */
static void sync_output_skips(void) {
    const char *covered;
    const char *cursor;
    char array[2048];
    char *line = NULL;
    size_t used = 0;
    bool loading = g_app.engine != OWE_ENGINE_RENDERER && g_app.handoff_pending;
    if (!g_app.hypr || !g_app.supervisor || (g_app.engine != OWE_ENGINE_RENDERER && !loading)) {
        /* The renderer that takes over next can be a new process, or a warm
         * one with an old list. It must receive the list again, also when the
         * list is empty. */
        g_skip_synced = false;
        return;
    }
    /* A renderer loading behind the shell's still reports ready only once it
     * has drawn, so it skips no output until it takes over. A warm renderer
     * would otherwise keep the list from its last video and never draw. */
    covered = loading ? "" : owed_hypr_covered_names(g_app.hypr);
    if (g_skip_synced && strcmp(covered, g_last_skip) == 0) {
        return;
    }
    used += (size_t)snprintf(array + used, sizeof(array) - used, "[");
    cursor = covered;
    while (*cursor && used < sizeof(array) - 3) {
        const char *end = strchr(cursor, ',');
        size_t len = end ? (size_t)(end - cursor) : strlen(cursor);
        char name[256];
        char *quoted;
        if (len >= sizeof(name)) {
            break;
        }
        memcpy(name, cursor, len);
        name[len] = '\0';
        quoted = owe_json_quote(name);
        if (quoted) {
            size_t needed = strlen(quoted) + (used > 1 ? 1 : 0);
            if (needed > sizeof(array) - used - 2) {
                free(quoted);
                return;
            }
            used += (size_t)snprintf(array + used, sizeof(array) - used, "%s%s",
                                     used > 1 ? "," : "", quoted);
            free(quoted);
        }
        cursor = end ? end + 1 : cursor + len;
    }
    snprintf(array + used, sizeof(array) - used, "]");
    if (asprintf(&line, "{\"cmd\":\"skip\",\"outputs\":%s}", array) >= 0 &&
        owed_supervisor_send(g_app.supervisor, line, NULL, 0) == 0) {
        copy_path(g_last_skip, sizeof(g_last_skip), covered);
        g_skip_synced = true;
    }
    free(line);
}

static void finish_media(const char *path, const char *kind) {
    if (load_if_needed(path, kind) != 0) {
        return;
    }
    apply_playback_state();
}

/* A still with a theme loop beside it plays the loop in its place once it has
 * settled: after a short wait for an intro the shell may still ask for, and
 * never during one. The loop starts and ends on its still. By default
 * ([loops] mode = "auto") it gives way to the still while animations are off,
 * while on battery, since decoding it costs several watts, or when it fails;
 * mode = "on" keeps playing on battery, and mode = "off" keeps the still.
 * A failed loop is not retried until the background changes. */
static void process_theme_loop(void) {
    owed_app_t *app = &g_app;
    bool want;
    if (!*app->loop_path || app->intro_active || app->login_intro_until_ms) {
        return;
    }
    if (*app->loop_still && strcmp(app->fail_path, app->loop_path) == 0) {
        copy_path(app->loop_failed, sizeof(app->loop_failed), app->loop_path);
    }
    want = theme_loop_eligible();
    if (*app->loop_still) {
        if (!want) {
            char still[PATH_MAX];
            copy_path(still, sizeof(still), app->loop_still);
            app->loop_still[0] = '\0';
            OWE_INFO("theme loop gives way to its still");
            set_source(still, OWE_KIND_STILL);
        }
    } else if (want && monotonic_ms() >= app->loop_at_ms && strcmp(app->source_kind, "still") == 0) {
        copy_path(app->loop_still, sizeof(app->loop_still), app->source_path);
        OWE_INFO("theme loop: %s", app->loop_path);
        set_source(app->loop_path, OWE_KIND_VIDEO);
    }
}

/* The shell keeps the still, but a release that failed may have reached it
 * late. Asking it to draw again costs nothing when it never let go. */
static void resync_shell(void) {
    owed_app_t *app = &g_app;
    int64_t now = monotonic_ms();
    if (!app->shell_resync || now < app->shell_retry_at_ms) return;
    if (owed_shell_plugin_set(true) != 0) {
        app->shell_retry_at_ms = now + SHELL_RESYNC_RETRY_MS;
        return;
    }
    app->shell_retry_at_ms = 0;
    app->shell_resync = false;
    OWE_INFO("shell background restored after a failed release");
}

/* The current source failed to load, or its battery poster failed while
 * posters are in use. */
static bool source_failed(void) {
    owed_app_t *app = &g_app;
    if (strcmp(app->fail_path, app->source_path) == 0) return true;
    return battery_poster_active() && strcmp(app->poster_fail_path, app->source_path) == 0;
}

/* A replacement shell starts with its still visible, forgetting our handoff.
 * Suspending it can map the same namespace as a transparent click catcher;
 * one extra idempotent call then leaves that surface alone. Do not restart or
 * reload the renderer just to repeat the shell half of an existing handoff. */
static void resuspend_shell(void) {
    owed_app_t *app = &g_app;
    int64_t now = monotonic_ms();
    if (owed_hypr_take_shell_background_opened(app->hypr))
        app->shell_resuspend_at_ms = now;
    if (app->engine != OWE_ENGINE_RENDERER || app->shell_enabled != 0) {
        app->shell_resuspend_at_ms = 0;
        return;
    }
    if (!app->shell_resuspend_at_ms || now < app->shell_resuspend_at_ms) return;
    app->shell_resuspend_at_ms = owed_shell_plugin_set(false) == 0
                                    ? 0 : monotonic_ms() + SHELL_RESYNC_RETRY_MS;
}

void owed_app_apply_policy(void) {
    owed_app_t *app = &g_app;
    char cache[PATH_MAX];
    char video[PATH_MAX];
    bool shell_engine;

    if (!*app->source_path) {
        return;
    }
    if (!battery_poster_active()) app->poster_fail_path[0] = '\0';
    /* A one-shot intro owns the renderer until it ends. Policy changes cancel
     * it through owed_app_poll_intro instead of tearing it down here. */
    if (app->intro_active) {
        return;
    }
    /* OWE owns video and GIF backgrounds only. A still background belongs to
     * Omarchy's shell, so the renderer never starts for one. */
    shell_engine = strcmp(app->source_kind, "still") == 0;
    if (shell_engine) {
        cancel_handoff("the background is a still again");
        if (app->engine != OWE_ENGINE_SHELL) {
            if (login_intro_waiting()) {
                return;
            }
            if (switch_to_shell() == 0) {
                OWE_INFO("engine: shell");
                return;
            }
            if (shell_starting()) return;
        } else {
            resync_shell();
            return;
        }
    }
    if (app->engine == OWE_ENGINE_SHELL && app->shell_enabled == 1) {
        /* Keep the shell's still on screen while the renderer loads behind
         * it; check_media_ready lets the shell go after the first frame. A
         * source that failed has nothing to load: a renderer kept or started
         * for it would never become ready, and the pending handoff would hold
         * the main loop on its 5 ms poll. */
        if (source_failed()) {
            cancel_handoff("the new background failed");
            return;
        }
        if (!app->handoff_pending) {
            if (ensure_renderer() != 0) {
                return;
            }
            app->handoff_pending = true;
            /* The delayed park only covers the shell taking the still over.
             * This renderer is now loading the video that replaces it. */
            app->shell_stop_at_ms = 0;
            OWE_INFO("renderer loading behind the shell's still");
        }
    } else if (app->engine != OWE_ENGINE_RENDERER || (!shell_engine && app->shell_enabled != 0)) {
        if (switch_to_renderer(shell_engine) != 0) {
            return;
        }
        OWE_INFO("engine: renderer");
    }
    if (app->job) {
        if (strcmp(app->loaded_kind, "video") == 0 && owed_policy_should_pause(app->policy))
            apply_playback_state();
        return;
    }
    if (strcmp(app->fail_path, app->source_path) == 0) {
        /* The new source failed. The renderer still shows the previous
         * media, so keep pause policy in control of it. */
        apply_playback_state();
        return;
    }
    copy_path(video, sizeof(video), app->source_path);

    if (strcmp(app->source_kind, "gif") == 0) {
        if (owed_transcode_gif_path(app->source_path, app->config.gif_fps, app->config.gif_crf,
                                    app->config.transcode_max_width,
                                    app->config.transcode_max_height, cache, sizeof(cache)) != 0) {
            OWE_ERROR("cannot resolve gif cache path: %s", app->source_path);
            copy_path(app->fail_path, sizeof(app->fail_path), app->source_path);
            return;
        }
        if (owed_transcode_file_ready(cache)) {
            snprintf(video, sizeof(video), "%s", cache);
        } else {
            app->job_is_poster = false;
            app->job = owed_async_gif(app->source_path, app->config.gif_fps, app->config.gif_crf,
                                      app->config.transcode_max_width,
                                      app->config.transcode_max_height);
            if (!app->job) {
                OWE_ERROR("cannot start gif job: %s", app->source_path);
                copy_path(app->fail_path, sizeof(app->fail_path), app->source_path);
            } else {
                OWE_INFO("gif transcode started for %s", app->source_path);
            }
            return;
        }
    }

    if (strcmp(app->source_kind, "video") != 0 && strcmp(app->source_kind, "gif") != 0) {
        finish_media(app->source_path, "still");
        return;
    }

    if (battery_poster_active()) {
        if (strcmp(app->poster_fail_path, app->source_path) == 0) {
            apply_playback_state();
            return;
        }
        if (owed_transcode_poster_path(video, cache, sizeof(cache)) != 0) {
            OWE_ERROR("cannot resolve poster path: %s", app->source_path);
            copy_path(app->poster_fail_path, sizeof(app->poster_fail_path), app->source_path);
            return;
        }
        if (owed_transcode_file_ready(cache)) {
            app->poster_fail_path[0] = '\0';
            finish_media(cache, "still");
            return;
        }
        if (strcmp(app->loaded_kind, "video") == 0) apply_playback_state();
        app->job_is_poster = true;
        app->job = owed_async_poster(video);
        if (!app->job) {
            OWE_ERROR("cannot start poster job: %s", app->source_path);
            copy_path(app->poster_fail_path, sizeof(app->poster_fail_path), app->source_path);
        } else {
            OWE_INFO("poster extraction started for %s", app->source_path);
        }
        return;
    }

    app->fail_path[0] = '\0';
    finish_media(video, "video");
}

void owed_app_on_job_done(void) {
    owed_app_t *app = &g_app;
    struct owed_async_result result;
    char input[PATH_MAX];

    if (!app->job) {
        return;
    }
    char *failed = app->job_is_poster ? app->poster_fail_path : app->fail_path;
    snprintf(input, sizeof(input), "%s", owed_async_job_input(app->job));
    if (owed_async_job_finish(app->job, &result) != 0) {
        OWE_WARN("job for %s produced no result", input);
        copy_path(failed, sizeof(app->fail_path), app->source_path);
    } else if (!result.ok) {
        OWE_ERROR("job failed for %s", input);
        copy_path(failed, sizeof(app->fail_path), app->source_path);
    } else {
        OWE_INFO("job done for %s", input);
    }
    owed_async_job_free(app->job);
    app->job = NULL;
    owed_app_apply_policy();
}

static void reset_after_restart(void) {
    /* A new renderer has none of the intro, so nothing of it is on screen now. */
    if (g_app.intro_active) {
        g_app.intro_renderer_lost = true;
        g_app.intro_shown = false;
        answer_intro_shown(false);
    }
    clear_prepared_intro();
    g_app.loaded_path[0] = '\0';
    g_app.loaded_kind[0] = '\0';
    g_load_path[0] = '\0';
    g_app.render_paused = -1;
    g_app.render_feeding = 0;
    g_app.fail_path[0] = '\0';
    g_app.poster_fail_path[0] = '\0';
    g_app.media_pending = false;
    g_app.media_ready = false;
    g_app.transition_from[0] = '\0';
    g_app.transition_release_pending = false;
    g_last_skip[0] = '\0';
    g_skip_synced = false;
    owed_supervisor_fade(g_app.supervisor, g_app.config.fade_ms);
}

void owed_app_on_renderer_restarted(void) {
    g_death_pending = false;
    g_crash_count = 0;
    reset_after_restart();
    owed_app_apply_policy();
}

/* A renderer that died while media was still loading counts against that
 * media. The death is counted once, when it is seen, so a replacement that
 * comes up late still counts it. */
static void note_renderer_death(void) {
    owed_app_t *app = &g_app;
    if (g_death_pending) {
        return;
    }
    g_death_pending = true;
    if (!*g_load_path) {
        g_crash_count = 0;
    } else if (g_crash_count > 0 && strcmp(g_crash_source, app->source_path) == 0 &&
               strcmp(g_crash_loaded, g_load_path) == 0) {
        g_crash_count++;
    } else {
        copy_path(g_crash_source, sizeof(g_crash_source), app->source_path);
        copy_path(g_crash_loaded, sizeof(g_crash_loaded), g_load_path);
        g_crash_count = 1;
    }
}

/* The renderer that replaces a dead one is up. After RENDER_CRASH_LIMIT
 * deaths in a row the background fails as a load would: a theme loop gives
 * way to its still, and a video goes back to the media that last played.
 * Without this the restart clears the failure and loads the same file into
 * the new renderer every two seconds. */
static void on_renderer_replaced(void) {
    owed_app_t *app = &g_app;
    g_death_pending = false;
    reset_after_restart();
    if (g_crash_count >= RENDER_CRASH_LIMIT && strcmp(g_crash_source, app->source_path) == 0) {
        bool poster = battery_poster_active() && strcmp(g_crash_loaded, app->source_path) != 0 &&
                      owe_kind_from_path(g_crash_loaded) == OWE_KIND_STILL;
        g_crash_count = 0;
        copy_path(poster ? app->poster_fail_path : app->fail_path,
                  sizeof(app->fail_path), app->source_path);
        OWE_WARN("renderer died %d times loading %s, giving up on it",
                 RENDER_CRASH_LIMIT, g_crash_loaded);
        /* process_theme_loop puts a failed theme loop's still back. */
        if (!*app->loop_still && *app->last_good_path &&
            strcmp(app->last_good_path, g_crash_loaded) != 0 &&
            load_if_needed(app->last_good_path, app->last_good_kind) == 0) {
            OWE_INFO("recovered to %s", app->last_good_path);
            apply_playback_state();
        }
    }
    owed_app_apply_policy();
}

static owed_file_id_t file_id_from_stat(const struct stat *st) {
    return (owed_file_id_t){.dev = st->st_dev, .ino = st->st_ino, .size = st->st_size,
                            .mtime = st->st_mtim, .ctime = st->st_ctim};
}

/* A file that is gone gets a zero id, which matches nothing. */
static owed_file_id_t file_id(const char *path) {
    struct stat st;
    if (stat(path, &st) == 0) {
        return file_id_from_stat(&st);
    }
    return (owed_file_id_t){0};
}

static bool file_is(const char *path, const owed_file_id_t *id) {
    owed_file_id_t now = file_id(path);
    return now.ino != 0 && now.dev == id->dev && now.ino == id->ino && now.size == id->size &&
           now.mtime.tv_sec == id->mtime.tv_sec && now.mtime.tv_nsec == id->mtime.tv_nsec &&
           now.ctime.tv_sec == id->ctime.tv_sec && now.ctime.tv_nsec == id->ctime.tv_nsec;
}

/* The daemon stops asking once a video is ready, but its playback can still
 * fail later in a renderer that stays up. */
static bool renderer_still_plays(const owed_app_t *app) {
    char reply[OWE_IPC_MAX_LINE];
    bool ready = false, error = false;
    if (owed_supervisor_send(app->supervisor, "{\"cmd\":\"status\"}", reply, sizeof(reply)) != 0) {
        return false;
    }
    yyjson_doc *doc = yyjson_read(reply, strlen(reply), 0);
    bool plays = render_status_doc(doc, &ready, &error, NULL, NULL, NULL, NULL) &&
                 ready && !error && render_status_matches(doc, app);
    yyjson_doc_free(doc);
    return plays;
}

/* Whether the renderer already plays what the background link names, from
 * files that have not been replaced since. Anything short of that, such as a
 * load that failed or a still, is left for a refresh to rebuild. */
bool owed_app_background_is_current(const char *resolved_path) {
    owed_app_t *app = &g_app;
    return app->engine == OWE_ENGINE_RENDERER && !app->intro_active && !app->job &&
           app->media_ready && !*app->fail_path && !*app->poster_fail_path &&
           strcmp(app->source_kind, "still") != 0 &&
           strcmp(*app->loop_still ? app->loop_still : app->source_path, resolved_path) == 0 &&
           file_is(resolved_path, &app->link_id) && file_is(app->source_path, &app->source_id) &&
           renderer_still_plays(app);
}

void owed_app_on_background_changed(const char *resolved_path) {
    owed_app_t *app = &g_app;
    owe_media_kind_t kind;

    if (!resolved_path || !*resolved_path) {
        return;
    }
    if (app->intro_active && !owed_app_intro_still_is(resolved_path)) {
        owed_app_stop_intro("background changed");
    }
    kind = owe_kind_from_path(resolved_path);
    if (kind == OWE_KIND_UNKNOWN) {
        OWE_WARN("unknown media kind: %s", resolved_path);
        return;
    }
    /* The link still names the still whose loop plays. A refresh has cleared
     * source_path, so it rebuilds the source from that still. */
    if (*app->source_path &&
        strcmp(*app->loop_still ? app->loop_still : app->source_path, resolved_path) == 0) {
        return;
    }
    app->loop_still[0] = '\0';
    app->loop_failed[0] = '\0';
    if (kind != OWE_KIND_STILL || owe_theme_loop_for(resolved_path, app->loop_path, sizeof(app->loop_path)) != 0) {
        app->loop_path[0] = '\0';
    }
    app->loop_at_ms = monotonic_ms() + THEME_LOOP_DELAY_MS;
    app->link_id = file_id(resolved_path);
    set_source(resolved_path, kind);
}

/* The source the renderer and shell follow: the linked background, or the
 * theme loop playing in place of its still. */
static void set_source(const char *path, owe_media_kind_t kind) {
    owed_app_t *app = &g_app;
    if (app->job) {
        owed_async_job_free(app->job);
        app->job = NULL;
    }
    /* The login intro was prepared for the still this replaces. The shell
     * still draws that still, so it takes it over before the new background
     * loads, as it would have at startup. A refresh has cleared source_path,
     * so the still is compared with the one the intro was prepared for. */
    if (app->login_intro_until_ms && strcmp(path, app->login_intro_still) != 0) {
        app->login_intro_until_ms = 0;
        clear_prepared_intro();
        if (app->engine == OWE_ENGINE_NONE && switch_to_shell() == 0) {
            OWE_INFO("engine: shell");
        }
    }
    /* A still that is on screen becomes the wipe source when the next
     * background is a video. */
    if (strcmp(app->source_kind, "still") == 0 && *app->source_path &&
        kind != OWE_KIND_STILL) {
        copy_path(app->transition_from, sizeof(app->transition_from), app->source_path);
    } else {
        app->transition_from[0] = '\0';
    }
    app->source_generation++;
    app->shell_retry_at_ms = 0;
    app->renderer_retry_at_ms = 0;
    snprintf(app->source_path, sizeof(app->source_path), "%s", path);
    snprintf(app->source_kind, sizeof(app->source_kind), "%s", owe_kind_to_string(kind));
    app->source_id = file_id(path);
    app->fail_path[0] = '\0';
    /* Crashes on an earlier selection, or on the file a refresh replaces, do
     * not use up the tries of this one. */
    g_crash_count = 0;
    g_load_path[0] = '\0';
    app->poster_fail_path[0] = '\0';
    owed_policy_recompute(app->policy);
    owed_app_apply_policy();
}

void owed_app_on_policy_changed(void) {
    owed_policy_recompute(g_app.policy);
    owed_app_apply_policy();
}

static void apply_manual_pause(void) {
    owed_app_t *app = &g_app;
    if (strcmp(app->loaded_kind, "video") != 0 || !*app->loaded_path) {
        return;
    }
    apply_playback_state();
}

static void on_signal(int sig) {
    int saved_errno = errno;
    char c = (char)sig;
    ssize_t n = write(g_sigpipe[1], &c, 1);
    (void)n;
    errno = saved_errno;
}

static void on_sigchld(int sig) {
    int saved_errno = errno;
    char c = (char)sig;
    ssize_t n = write(g_sigchld[1], &c, 1);
    (void)n;
    errno = saved_errno;
}

static bool blocklist_active(void) {
    owed_app_t *app = &g_app;
    DIR *dir;
    struct dirent *ent;
    bool found = false;

    if (app->config.blocklist_count <= 0) {
        return false;
    }
    dir = opendir("/proc");
    if (!dir) {
        return false;
    }
    int proc_fd = dirfd(dir);
    while (!found && (ent = readdir(dir)) != NULL) {
        char path[320];
        char comm[128];
        int fd;
        ssize_t n;
        int i;

        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
            continue;
        }
        if (snprintf(path, sizeof(path), "%s/comm", ent->d_name) >= (int)sizeof(path)) {
            continue;
        }
        fd = openat(proc_fd, path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        do {
            n = read(fd, comm, sizeof(comm) - 1);
        } while (n < 0 && errno == EINTR);
        close(fd);
        if (n <= 0) {
            continue;
        }
        comm[n] = '\0';
        comm[strcspn(comm, "\n")] = '\0';
        for (i = 0; i < app->config.blocklist_count; i++) {
            if (strcmp(comm, app->config.blocklist[i]) == 0) {
                OWE_DEBUG("blocklist match: %s", comm);
                found = true;
                break;
            }
        }
    }
    closedir(dir);
    return found;
}

static bool every_ms(int64_t *last_ms, int interval_ms) {
    int64_t now_ms = monotonic_ms();
    if (*last_ms == 0 || now_ms - *last_ms >= interval_ms) {
        *last_ms = now_ms;
        return true;
    }
    return false;
}

static void usage(const char *argv0) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --socket PATH   IPC socket path (default: $XDG_RUNTIME_DIR/owe/owed.sock)\n"
            "  --prepare-intro PATH  Prepare a login intro before the shell handoff\n"
            "  --verbose       Enable debug logging\n"
            "  --help          Show this help\n",
            argv0);
}

int main(int argc, char **argv) {
    char socket_path[PATH_MAX];
    char config_path[PATH_MAX];
    char lock_path[PATH_MAX + 32];
    char runtime[PATH_MAX];
    bool verbose = false;
    const char *startup_intro = NULL;
    bool blocklisted = false;
    int64_t tick_ms = 0;
    int i;
    char resolved[PATH_MAX];

    if (owe_socket_path_daemon(socket_path, sizeof(socket_path)) != 0) {
        fprintf(stderr, "owed: cannot resolve socket path\n");
        return 1;
    }
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            snprintf(socket_path, sizeof(socket_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--prepare-intro") == 0 && i + 1 < argc) {
            startup_intro = argv[++i];
        } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
            verbose = true;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    owe_log_init("owed", verbose ? OWE_LOG_DEBUG : OWE_LOG_INFO);

    if (owe_xdg_runtime_dir(runtime, sizeof(runtime)) != 0) {
        return 1;
    }
    snprintf(lock_path, sizeof(lock_path), "%s/owe", runtime);
    owe_mkdir_p(lock_path);
    snprintf(lock_path, sizeof(lock_path), "%s/owe/owed.lock", runtime);
    g_lock_fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (g_lock_fd < 0 || flock(g_lock_fd, LOCK_EX | LOCK_NB) != 0) {
        fprintf(stderr, "owed: another instance is already running\n");
        if (g_lock_fd >= 0) {
            close(g_lock_fd);
        }
        return 1;
    }

    if (pipe2(g_sigpipe, O_NONBLOCK | O_CLOEXEC) != 0 ||
        pipe2(g_sigchld, O_NONBLOCK | O_CLOEXEC) != 0) {
        OWE_ERROR("pipe failed");
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, on_sigchld);

    memset(&g_app, 0, sizeof(g_app));
    g_app.running = true;
    g_app.render_paused = -1;
    owe_config_defaults(&g_app.config);
    if (owe_config_load_default(&g_app.config) == 0) {
        if (owe_config_path(config_path, sizeof(config_path)) == 0 && access(config_path, F_OK) == 0) {
            OWE_INFO("config loaded from %s", config_path);
        } else {
            OWE_INFO("no config at %s, using defaults", config_path);
        }
    } else {
        OWE_WARN("Cannot load config, using defaults");
    }
    g_app.supervisor = owed_supervisor_new(socket_path);
    g_app.policy = owed_policy_new();
    g_app.watch = owed_watch_new();
    if (!g_app.supervisor || !g_app.policy || !g_app.watch) {
        OWE_ERROR("daemon init failed");
        return 1;
    }
    bool have_bg = owed_watch_resolve_current(resolved, sizeof(resolved)) == 0;
    bool prewarmed = false;
    if (have_bg && startup_intro && *startup_intro &&
        owe_kind_from_path(resolved) == OWE_KIND_STILL) {
        /* Spawn owe-render before Hyprland IPC queries and cache cleanup so
         * Wayland/EGL/libmpv initialization overlaps daemon startup. */
        prewarmed = owed_supervisor_prewarm(g_app.supervisor) == 0;
    }
    owed_transcode_set_cache_limit(g_app.config.cache_max_mb);
    owed_transcode_cleanup_cache();

    g_app.hypr = owed_hypr_new();
    g_app.power = owed_power_new();
    g_app.ipc = owed_ipc_new(socket_path);
    if (!g_app.ipc) {
        OWE_ERROR("ipc init failed");
        if (prewarmed) owed_supervisor_stop(g_app.supervisor);
        return 1;
    }
    g_app.engine = OWE_ENGINE_NONE;
    g_app.shell_enabled = -1;
    g_app.shell_start_until_ms = monotonic_ms() + SHELL_START_WAIT_MS;
    owed_policy_recompute(g_app.policy);

    if (have_bg) {
        /* Decode offscreen while Quickshell builds its desktop. The shell
         * keeps its own still until it asks for the intro. */
        if (startup_intro && *startup_intro && owe_kind_from_path(resolved) == OWE_KIND_STILL &&
            !(g_app.hypr && owed_hypr_animations_off(g_app.hypr))) {
            char startup_loop[4096] = "";
            if (!owe_loops_should_play(&g_app.config, false, owed_power_on_battery(g_app.power)) ||
                owe_theme_loop_for(resolved, startup_loop, sizeof(startup_loop)) != 0) {
                startup_loop[0] = '\0';
            }
            if (prepare_intro_for(startup_intro, true, startup_loop) == 0) {
                g_app.login_intro_until_ms = monotonic_ms() + LOGIN_INTRO_WAIT_MS;
                copy_path(g_app.login_intro_still, sizeof(g_app.login_intro_still), resolved);
                OWE_INFO("login intro prepared, the shell keeps the still until it asks");
            } else {
                if (prewarmed && !owed_supervisor_starting(g_app.supervisor)) {
                    owed_supervisor_stop(g_app.supervisor);
                }
                OWE_WARN("startup intro preparation failed: %s", startup_intro);
            }
        } else if (prewarmed) {
            owed_supervisor_stop(g_app.supervisor);
        }
        owed_app_on_background_changed(resolved);
    } else {
        OWE_WARN("no current background symlink yet");
    }

    /* Startup calls can queue bus signals that poll() will not wake for. */
    owed_power_poll(g_app.power);

    OWE_INFO("ready, socket=%s", socket_path);

    while (g_app.running) {
        struct pollfd pfds[10 + OWE_IPC_MAX_CLIENTS];
        int n = 0;
        int rc;
        int have_job = g_app.job != NULL;
        unsigned long job_generation = g_app.source_generation;

        pfds[n].fd = g_sigpipe[0];
        pfds[n].events = POLLIN;
        n++;
        pfds[n].fd = g_sigchld[0];
        pfds[n].events = POLLIN;
        n++;
        if (owed_watch_fd(g_app.watch) >= 0) {
            pfds[n].fd = owed_watch_fd(g_app.watch);
            pfds[n].events = POLLIN;
            n++;
        }
        if (owed_hypr_event_fd(g_app.hypr) >= 0) {
            pfds[n].fd = owed_hypr_event_fd(g_app.hypr);
            pfds[n].events = POLLIN;
            n++;
        }
        if (owed_power_fd_system(g_app.power) >= 0) {
            pfds[n].fd = owed_power_fd_system(g_app.power);
            pfds[n].events = POLLIN;
            n++;
        }
        if (owed_ipc_fd(g_app.ipc) >= 0) {
            pfds[n].fd = owed_ipc_fd(g_app.ipc);
            pfds[n].events = POLLIN;
            n++;
        }
        if (have_job) {
            pfds[n].fd = owed_async_job_fd(g_app.job);
            pfds[n].events = POLLIN;
            n++;
        }
        int n_ipc_clients = owed_ipc_pollfds(g_app.ipc, &pfds[n]);
        n += n_ipc_clients;

        /* Catch the first decoded frame promptly; sleep until the next event
         * or deadline when the shell holds a still and no renderer is running. */
        rc = poll(pfds, (nfds_t)n,
                  daemon_poll_timeout_ms(monotonic_ms(), tick_ms, have_job, n_ipc_clients > 0));
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            OWE_ERROR("poll failed: %s", strerror(errno));
            break;
        }
        for (i = 0; i < n; i++) {
            if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
                continue;
            }
            if (pfds[i].fd == g_sigpipe[0]) {
                char c;
                while (read(g_sigpipe[0], &c, 1) == 1) {
                }
                g_app.running = false;
                break;
            } else if (pfds[i].fd == g_sigchld[0]) {
                char c;
                while (read(g_sigchld[0], &c, 1) == 1) {
                }
                owed_supervisor_reap(g_app.supervisor);
                if (g_app.running && g_app.engine == OWE_ENGINE_RENDERER &&
                    !g_app.intro_active && !owed_render_is_alive(g_app.supervisor)) {
                    OWE_WARN("renderer died, restarting");
                    note_renderer_death();
                    int started = owed_supervisor_ensure_running(g_app.supervisor);
                    if (started == 0) {
                        on_renderer_replaced();
                    } else if (started < 0) {
                        OWE_ERROR("renderer restart failed");
                    }
                }
            } else if (pfds[i].fd == owed_watch_fd(g_app.watch)) {
                owed_watch_poll(g_app.watch);
            } else if (pfds[i].fd == owed_hypr_event_fd(g_app.hypr)) {
                owed_hypr_poll(g_app.hypr);
            } else if (pfds[i].fd == owed_ipc_fd(g_app.ipc)) {
                owed_ipc_accept(g_app.ipc);
            } else if (have_job && job_generation == g_app.source_generation &&
                       pfds[i].fd == owed_async_job_fd(g_app.job)) {
                owed_app_on_job_done();
            }
        }
        if (!g_app.running) break;
        owed_ipc_poll_clients(g_app.ipc);
        if (!g_app.running) break;
        owed_power_poll(g_app.power);
        poll_late_renderer();
        check_media_ready();
        release_held_transition();
        owed_app_poll_intro();
        sync_output_skips();
        process_shell_handoff();
        process_theme_loop();
        if (g_app.engine == OWE_ENGINE_RENDERER && !g_app.intro_active &&
            !owed_render_is_alive(g_app.supervisor)) {
            note_renderer_death();
            if (owed_supervisor_ensure_running(g_app.supervisor) == 0) on_renderer_replaced();
        }
        owed_app_apply_policy();
        resuspend_shell();

        if (need_periodic_tick()) {
            if (every_ms(&tick_ms, 2000)) {
                owed_hypr_tick(g_app.hypr);
                if (g_app.engine == OWE_ENGINE_RENDERER && blocklist_active() != blocklisted) {
                    blocklisted = !blocklisted;
                    owed_policy_set_blocklisted(g_app.policy, blocklisted);
                    apply_manual_pause();
                }
            }
        } else {
            tick_ms = 0;
        }
    }

    OWE_INFO("shutdown");
    if (g_app.shell_enabled == 0) {
        /* The shell draws its still a few frames after it answers. Stopping
         * the renderer before then leaves the screen empty in between, which
         * a logout showed as a black flash. */
        if (owed_shell_plugin_set(true) == 0) {
            /* A signal cuts a sleep short, so wait out the whole allowance. */
            int64_t until = monotonic_ms() + SHUTDOWN_HANDBACK_MS;
            int64_t left;
            while ((left = until - monotonic_ms()) > 0 && owed_render_is_alive(g_app.supervisor))
                usleep((useconds_t)left * 1000);
        }
    }
    if (g_app.job) {
        owed_async_job_free(g_app.job);
        g_app.job = NULL;
    }
    clear_prepared_intro();
    owed_ipc_free(g_app.ipc);
    owed_supervisor_free(g_app.supervisor);
    owed_power_free(g_app.power);
    owed_hypr_free(g_app.hypr);
    owed_watch_free(g_app.watch);
    owed_policy_free(g_app.policy);
    close(g_sigpipe[0]);
    close(g_sigpipe[1]);
    close(g_sigchld[0]);
    close(g_sigchld[1]);
    if (g_lock_fd >= 0) {
        close(g_lock_fd);
    }
    return 0;
}
