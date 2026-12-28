#define main owed_main
#include "../src/daemon/main.c"
#undef main

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

struct owed_power { bool locked; bool sleeping; bool battery; int fd; int64_t retry_at; };
struct owed_hypr { bool locked; bool off; bool fullscreen; bool screensaver; int event_fd; int monitor_refreshes; int max_w; int max_h; };
struct owed_supervisor { int starts; int stops; bool feeding; bool paused; bool fail_start; bool fail_load; int loads; bool down; bool last_hold; bool late_ready; };
static char covered_names[1024];
static int skip_sends;
static char supervisor_reply[1024] = "{\"status\":\"ok\"}";
static char supervisor_last[2048];
static bool supervisor_fails;
/* Sends of lines that contain this text fail. */
static const char *supervisor_fail_cmd;
const char *owed_hypr_covered_names(struct owed_hypr *h) { (void)h; return covered_names; }
int owed_supervisor_send(struct owed_supervisor *s, const char *line, char *reply,
                         unsigned long reply_len) {
    yyjson_doc *doc;
    (void)s;
    snprintf(supervisor_last, sizeof(supervisor_last), "%s", line);
    doc = yyjson_read(line, strlen(line), 0);
    CHECK(doc);
    yyjson_doc_free(doc);
    skip_sends++;
    if (supervisor_fails || (supervisor_fail_cmd && strstr(line, supervisor_fail_cmd))) {
        return -1;
    }
    if (reply && reply_len > 0) {
        snprintf(reply, reply_len, "%s", supervisor_reply);
    }
    return 0;
}

bool owed_power_locked(struct owed_power *p) { return p && p->locked; }
bool owed_power_sleeping(struct owed_power *p) { return p && p->sleeping; }
bool owed_power_on_battery(struct owed_power *p) { return p && p->battery; }
int owed_power_fd_system(struct owed_power *p) { return p ? p->fd : -1; }
int64_t owed_power_retry_at_ms(struct owed_power *p) { return p && p->fd < 0 ? p->retry_at : 0; }
bool owed_hypr_locked(struct owed_hypr *h) { return h && h->locked; }
bool owed_hypr_all_monitors_off(struct owed_hypr *h) { return h && h->off; }
bool owed_hypr_any_fullscreen(struct owed_hypr *h) { return h && h->fullscreen; }
bool owed_hypr_screensaver(struct owed_hypr *h) { return h && h->screensaver; }
bool owed_hypr_any_window_visible(struct owed_hypr *h) { (void)h; return false; }
bool owed_hypr_animations_off(struct owed_hypr *h) { (void)h; return false; }
int owed_hypr_event_fd(struct owed_hypr *h) { return h ? h->event_fd : -1; }
void owed_hypr_max_output_size(struct owed_hypr *h, int *w, int *h_out) {
    if (w) *w = h ? h->max_w : 0;
    if (h_out) *h_out = h ? h->max_h : 0;
}
void owed_hypr_refresh_monitors(struct owed_hypr *h) { if (h) h->monitor_refreshes++; }
int owed_render_is_alive(struct owed_supervisor *s) { return s != NULL && !s->down; }
int owed_supervisor_feed_start(struct owed_supervisor *s) {
    s->starts++;
    s->feeding = true;
    s->paused = false;
    return 0;
}
int owed_supervisor_feed_stop(struct owed_supervisor *s) {
    s->stops++;
    s->feeding = false;
    return 0;
}
int owed_supervisor_pause(struct owed_supervisor *s) { s->paused = true; return 0; }
int owed_supervisor_resume(struct owed_supervisor *s) { s->paused = false; return 0; }
int owed_supervisor_load(struct owed_supervisor *s, const char *path, const char *kind,
                         const char *from, bool hold) {
    s->loads++; (void)path; (void)kind; (void)from;
    s->last_hold = hold;
    return s->fail_load ? -1 : 0;
}
int owed_supervisor_ensure_running(struct owed_supervisor *s) {
    s->starts++;
    if (s->fail_start) return -1;
    s->down = false;
    return 0;
}
void owed_supervisor_stop(struct owed_supervisor *s) { s->stops++; }
int owed_supervisor_poll_start(struct owed_supervisor *s) {
    bool ready = s->late_ready;
    s->late_ready = false;
    return ready;
}
bool owed_supervisor_starting(struct owed_supervisor *s) { return s->late_ready; }
static int intro_show_calls;
int owed_supervisor_intro_show(struct owed_supervisor *s) { (void)s; intro_show_calls++; return 0; }
int owed_supervisor_fade(struct owed_supervisor *s, int ms) { (void)s; (void)ms; return 0; }

static int shell_plugin_calls;
static bool shell_plugin_enabled;
static bool shell_plugin_fail;
static int shell_plugin_delay_ms;

int owed_shell_plugin_set(bool enabled) {
    shell_plugin_calls++;
    shell_plugin_enabled = enabled;
    if (shell_plugin_delay_ms > 0) {
        usleep((useconds_t)shell_plugin_delay_ms * 1000);
    }
    return shell_plugin_fail ? -1 : 0;
}

static char video_cache_ready_path[512];
static bool video_cache_ready;
static int video_job_starts;
static int video_job_frees;
static int video_job_last_w;
static int video_job_last_h;
static int video_job_result_ok;
static bool video_job_result_passthrough;
static char video_job_result_out[4096];
static bool video_job_spawn_ok;

int owed_transcode_gif_path(const char *gif_path, int fps, int crf, int max_w, int max_h,
                            char *out_mp4, unsigned long out_len) {
    (void)gif_path; (void)fps; (void)crf; (void)max_w; (void)max_h; (void)out_mp4; (void)out_len;
    return -1;
}
int owed_transcode_video_path(const char *video_path, int crf, int max_w, int max_h,
                              char *out_mp4, unsigned long out_len) {
    (void)video_path;
    snprintf(out_mp4, out_len, "/cache/video-%d-%dx%d.mp4", crf, max_w, max_h);
    return 0;
}
static bool poster_path_ok;
int owed_transcode_poster_path(const char *video_path, char *out_png, unsigned long out_len) {
    (void)video_path;
    snprintf(out_png, out_len, "/poster.png");
    return poster_path_ok ? 0 : -1;
}
bool owed_transcode_file_ready(const char *path) {
    return video_cache_ready && path && strcmp(path, video_cache_ready_path) == 0;
}
owed_async_job_t *owed_async_gif(const char *gif_path, int fps, int crf, int max_w, int max_h) {
    (void)gif_path; (void)fps; (void)crf; (void)max_w; (void)max_h;
    return NULL;
}
owed_async_job_t *owed_async_video(const char *video_path, int crf, int max_w, int max_h) {
    (void)video_path; (void)crf;
    video_job_starts++;
    video_job_last_w = max_w;
    video_job_last_h = max_h;
    return video_job_spawn_ok ? (owed_async_job_t *)(uintptr_t)2 : NULL;
}
owed_async_job_t *owed_async_poster(const char *video_path) { (void)video_path; return NULL; }
const char *owed_async_job_input(owed_async_job_t *job) { (void)job; return g_app.source_path; }
int owed_async_job_finish(owed_async_job_t *job, struct owed_async_result *result) {
    memset(result, 0, sizeof(*result));
    if (job == (owed_async_job_t *)(uintptr_t)2) {
        result->ok = video_job_result_ok;
        result->passthrough = video_job_result_passthrough;
        snprintf(result->out, sizeof(result->out), "%s", video_job_result_out);
        return 0;
    }
    result->ok = 0;
    return 0;
}
void owed_async_job_free(owed_async_job_t *job) {
    if (job == (owed_async_job_t *)(uintptr_t)2) video_job_frees++;
}

static void apply(void) {
    owed_policy_recompute(g_app.policy);
    apply_playback_state();
}

int main(void) {
    struct owed_power power = {0};
    struct owed_hypr hypr = {.locked = true};
    struct owed_supervisor renderer = {0};
    g_app.engine = OWE_ENGINE_RENDERER;
    g_app.power = &power;
    g_app.hypr = &hypr;
    g_app.supervisor = &renderer;
    g_app.policy = owed_policy_new();
    CHECK(g_app.policy);
    strcpy(g_app.loaded_path, "/video.mp4");
    strcpy(g_app.loaded_kind, "video");
    apply();
    CHECK(renderer.feeding && !renderer.paused && renderer.starts == 1);
    apply();
    CHECK(renderer.starts == 1);

    hypr.off = true;
    apply();
    CHECK(!renderer.feeding && renderer.paused && renderer.stops == 1);
    apply();
    CHECK(renderer.starts == 1 && renderer.stops == 1);
    hypr.off = false;
    apply();
    CHECK(renderer.feeding && !renderer.paused && renderer.starts == 2);

    power.sleeping = true;
    apply();
    CHECK(!renderer.feeding && renderer.paused);
    power.sleeping = false;
    apply();
    CHECK(renderer.feeding && !renderer.paused);
    owed_policy_set_manual_pause(g_app.policy, true);
    apply();
    CHECK(!renderer.feeding && renderer.paused);
    owed_policy_set_manual_pause(g_app.policy, false);
    apply();
    CHECK(renderer.feeding && !renderer.paused);

    /* All monitors off pause the video, also with always-animate. */
    g_app.always_animate = true;
    hypr.off = true;
    owed_policy_recompute(g_app.policy);
    CHECK(owed_policy_should_pause(g_app.policy));
    CHECK(strcmp(owed_policy_reason(g_app.policy), "dpms-off") == 0);
    hypr.off = false;
    owed_policy_recompute(g_app.policy);
    CHECK(!owed_policy_should_pause(g_app.policy));
    CHECK(strcmp(owed_policy_reason(g_app.policy), "always-animate") == 0);
    g_app.always_animate = false;
    owed_policy_recompute(g_app.policy);

    /* A fullscreen screensaver overlay pauses video, also with always-animate,
     * and resumes cleanly once the overlay closes. */
    hypr.locked = false;
    apply();
    CHECK(!owed_policy_should_pause(g_app.policy) && !renderer.paused);
    hypr.screensaver = true;
    apply();
    CHECK(owed_policy_should_pause(g_app.policy));
    CHECK(strcmp(owed_policy_reason(g_app.policy), "screensaver") == 0);
    CHECK(renderer.paused);
    g_app.always_animate = true;
    apply();
    CHECK(owed_policy_should_pause(g_app.policy));
    CHECK(strcmp(owed_policy_reason(g_app.policy), "screensaver") == 0);
    CHECK(renderer.paused);
    hypr.off = true;
    apply();
    CHECK(strcmp(owed_policy_reason(g_app.policy), "dpms-off") == 0);
    hypr.off = false;
    hypr.screensaver = false;
    apply();
    CHECK(!owed_policy_should_pause(g_app.policy));
    CHECK(strcmp(owed_policy_reason(g_app.policy), "always-animate") == 0);
    CHECK(!renderer.paused);
    g_app.always_animate = false;
    apply();
    CHECK(!owed_policy_should_pause(g_app.policy));
    CHECK(strcmp(owed_policy_reason(g_app.policy), "visible") == 0);
    hypr.locked = true;
    apply();

    finish_media("/still.png", "still");
    CHECK(!renderer.feeding && !g_app.render_feeding);
    CHECK(strcmp(g_app.loaded_kind, "still") == 0);
    hypr.locked = false;
    owed_policy_recompute(g_app.policy);
    finish_media("/still.png", "still");
    CHECK(!renderer.feeding && !renderer.paused);

    /* A logind lock follows the same path as a Hyprland lock. */
    power.locked = true;
    owed_policy_recompute(g_app.policy);
    finish_media("/video.mp4", "video");
    CHECK(renderer.feeding);
    power.battery = true;
    strcpy(g_app.config.battery_mode, "pause");
    apply();
    CHECK(!renderer.feeding && renderer.paused);
    g_app.always_animate = true;
    apply();
    CHECK(renderer.feeding && !renderer.paused);
    g_app.always_animate = false;
    power.battery = false;
    owed_policy_set_idle_pause(g_app.policy, true);
    apply();
    CHECK(!renderer.feeding && renderer.paused);
    owed_policy_set_idle_pause(g_app.policy, false);
    owed_policy_set_blocklisted(g_app.policy, true);
    apply();
    CHECK(!renderer.feeding && renderer.paused);
    owed_policy_set_blocklisted(g_app.policy, false);
    apply();
    CHECK(renderer.feeding && !renderer.paused);
    power.battery = true;
    strcpy(g_app.config.battery_mode, "poster");
    owed_policy_recompute(g_app.policy);
    finish_media("/poster.png", "still");
    CHECK(!renderer.feeding && !g_app.render_feeding);
    power.locked = false;
    owed_policy_recompute(g_app.policy);
    CHECK(owed_policy_should_pause(g_app.policy));
    CHECK(owed_policy_should_poster(g_app.policy));
    power.battery = false;
    owed_policy_recompute(g_app.policy);
    CHECK(!owed_policy_should_poster(g_app.policy));

    /* A still background belongs to the shell and never starts the renderer. */
    renderer.starts = 0;
    renderer.stops = 0;
    renderer.feeding = false;
    renderer.paused = false;
    g_app.engine = OWE_ENGINE_NONE;
    g_app.shell_enabled = 0;
    g_app.render_feeding = 0;
    strcpy(g_app.source_path, "/still.png");
    strcpy(g_app.source_kind, "still");
    g_app.loaded_path[0] = '\0';
    g_app.loaded_kind[0] = '\0';
    shell_plugin_calls = 0;
    owed_app_apply_policy();
    CHECK(g_app.engine == OWE_ENGINE_SHELL);
    CHECK(renderer.starts == 0 && !renderer.feeding);
    CHECK(shell_plugin_calls == 1 && shell_plugin_enabled);

    /* Failed startup retries without marking the media itself as failed. */
    strcpy(g_app.source_path, "/retry.mp4");
    strcpy(g_app.source_kind, "video");
    renderer.fail_start = true;
    owed_app_apply_policy();
    CHECK(!*g_app.fail_path && renderer.starts == 1);
    owed_app_apply_policy();
    CHECK(renderer.starts == 1);
    renderer.fail_start = false;
    g_app.renderer_retry_at_ms = 0;
    owed_app_apply_policy();
    CHECK(renderer.starts == 2 && !strcmp(g_app.loaded_path, "/retry.mp4"));

    /* A video replacing the shell's still loads behind it, and the shell lets
     * go only once the renderer has drawn the first frame. Releasing it
     * earlier showed an empty background until then. */
    g_app.engine = OWE_ENGINE_SHELL;
    g_app.shell_enabled = 1;
    g_app.loaded_path[0] = '\0';
    g_app.loaded_kind[0] = '\0';
    int loads_before_handoff = renderer.loads;
    shell_plugin_calls = 0;
    /* The renderer still holds the frame it paused for the shell. The new
     * video plays behind the still, so its fade reveals moving frames. */
    renderer.paused = true;
    g_app.render_paused = -1;
    owed_app_apply_policy();
    CHECK(g_app.engine == OWE_ENGINE_SHELL && g_app.shell_enabled == 1 && g_app.handoff_pending);
    CHECK(renderer.loads == loads_before_handoff + 1 && shell_plugin_calls == 0);
    CHECK(!renderer.paused && g_app.render_paused == 0);
    /* The shell's still covers the renderer, so the fade waits for it. */
    CHECK(renderer.last_hold);
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":false,\"error\":\"\"}");
    check_media_ready();
    CHECK(g_app.engine == OWE_ENGINE_SHELL && g_app.handoff_pending && shell_plugin_calls == 0);

    /* A failed shell disable keeps the shell's still and retries the handoff. */
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true,\"error\":\"\",\"path\":\"/retry.mp4\",\"kind\":\"video\"}");
    shell_plugin_fail = true;
    check_media_ready();
    CHECK(g_app.engine == OWE_ENGINE_SHELL && g_app.shell_enabled == 1 && !g_app.handoff_pending);
    CHECK(g_app.renderer_retry_at_ms > 0);
    shell_plugin_fail = false;
    g_app.renderer_retry_at_ms = 0;
    owed_app_apply_policy();
    CHECK(g_app.handoff_pending && renderer.loads == loads_before_handoff + 2);
    /* A lost transition-start would leave the still over the video, so it is
     * sent again until the renderer accepts it. */
    supervisor_fail_cmd = "transition-start";
    check_media_ready();
    CHECK(g_app.engine == OWE_ENGINE_RENDERER && g_app.shell_enabled == 0 && !g_app.handoff_pending);
    CHECK(strstr(supervisor_last, "transition-start") && g_app.transition_release_pending);
    release_held_transition();
    CHECK(g_app.transition_release_pending);
    supervisor_fail_cmd = NULL;
    release_held_transition();
    CHECK(strstr(supervisor_last, "transition-start") && !g_app.transition_release_pending);
    /* Once the shell owns the background again, nothing shows the held still,
     * and the daemon returns to its idle poll. */
    g_app.transition_release_pending = true;
    g_app.engine = OWE_ENGINE_SHELL;
    release_held_transition();
    CHECK(!g_app.transition_release_pending);
    g_app.engine = OWE_ENGINE_RENDERER;
    strcpy(supervisor_reply, "{\"status\":\"ok\"}");

    /* Going back to a still while the video loads keeps the shell and stops
     * the renderer behind it. */
    g_app.engine = OWE_ENGINE_SHELL;
    g_app.shell_enabled = 1;
    g_app.loaded_path[0] = '\0';
    owed_app_apply_policy();
    CHECK(g_app.handoff_pending);
    strcpy(g_app.source_path, "/still.png");
    strcpy(g_app.source_kind, "still");
    owed_app_apply_policy();
    CHECK(!g_app.handoff_pending && g_app.engine == OWE_ENGINE_SHELL && !*g_app.loaded_path);
    strcpy(g_app.source_path, "/retry.mp4");
    strcpy(g_app.source_kind, "video");
    g_app.engine = OWE_ENGINE_RENDERER;
    g_app.shell_enabled = 0;
    /* The status polls above went through the renderer stub too. */
    skip_sends = 0;

    /* A failed shell command is also rate limited while the still falls back. */
    strcpy(g_app.source_path, "/still.png");
    strcpy(g_app.source_kind, "still");
    shell_plugin_fail = true;
    int calls = shell_plugin_calls;
    int64_t before = monotonic_ms();
    owed_app_apply_policy();
    CHECK(shell_plugin_calls == calls + 1 && g_app.shell_retry_at_ms >= before + 25000);
    owed_app_apply_policy();
    CHECK(shell_plugin_calls == calls + 1);
    /* During the startup window, a failed re-enable retries at 1 s instead of 30 s. */
    g_app.shell_retry_at_ms = 0;
    g_app.shell_start_until_ms = monotonic_ms() + SHELL_START_WAIT_MS;
    before = monotonic_ms();
    owed_app_apply_policy();
    CHECK(shell_plugin_calls == calls + 2 && g_app.shell_retry_at_ms > before &&
          g_app.shell_retry_at_ms <= before + SHELL_START_RETRY_MS + 500);
    /* A slow failing shell call still waits the full retry delay after returning. */
    g_app.shell_retry_at_ms = 0;
    shell_plugin_delay_ms = 120;
    owed_app_apply_policy();
    int64_t after = monotonic_ms();
    shell_plugin_delay_ms = 0;
    CHECK(shell_plugin_calls == calls + 3 &&
          g_app.shell_retry_at_ms >= after + SHELL_START_RETRY_MS - 50 &&
          g_app.shell_retry_at_ms <= after + SHELL_START_RETRY_MS + 500);
    g_app.shell_start_until_ms = 0;
    shell_plugin_fail = false;
    g_app.shell_retry_at_ms = 0;
    owed_app_apply_policy();
    CHECK(g_app.engine == OWE_ENGINE_SHELL);

    /* A video holds its frame while the shell takes the still, so the renderer
     * decodes and commits nothing until it parks. A failed handoff resumes it. */
    for (int fail = 1; fail >= 0; fail--) {
        g_app.engine = OWE_ENGINE_RENDERER;
        g_app.shell_enabled = 0;
        g_app.shell_retry_at_ms = 0;
        g_app.render_paused = 0;
        renderer.paused = false;
        strcpy(g_app.loaded_path, "/retry.mp4");
        strcpy(g_app.loaded_kind, "video");
        shell_plugin_fail = fail;
        owed_app_apply_policy();
        if (fail) {
            CHECK(g_app.engine == OWE_ENGINE_RENDERER && !renderer.paused);
        } else {
            CHECK(g_app.engine == OWE_ENGINE_SHELL && renderer.paused && g_app.render_paused == -1);
        }
    }
    renderer.paused = false;

    /* A new renderer receives feed state and media again. */
    g_app.engine = OWE_ENGINE_RENDERER;
    g_app.shell_enabled = 0;
    strcpy(g_app.source_path, "/retry.mp4");
    strcpy(g_app.source_kind, "video");
    power.locked = true;
    owed_policy_recompute(g_app.policy);
    g_app.render_feeding = 1;
    strcpy(g_last_skip, "DP-1");
    int starts = renderer.starts, loads = renderer.loads;
    owed_app_on_renderer_restarted();
    CHECK(renderer.starts == starts + 1 && renderer.loads == loads + 1);
    /* No shell still covers a renderer that is the engine, so it never holds. */
    CHECK(!renderer.last_hold);
    CHECK(g_app.render_feeding && !*g_last_skip && g_app.media_pending);
    /* Poster setup failures must not poison the playable source on AC. */
    power.locked = false;
    for (int path_ok = 0; path_ok <= 1; path_ok++) {
        poster_path_ok = path_ok;
        power.battery = true;
        g_app.loaded_path[0] = '\0';
        g_app.loaded_kind[0] = '\0';
        owed_app_on_policy_changed();
        CHECK(!*g_app.fail_path && !strcmp(g_app.poster_fail_path, g_app.source_path));
        power.battery = false;
        owed_app_on_policy_changed();
        CHECK(!*g_app.poster_fail_path && !strcmp(g_app.loaded_path, g_app.source_path));
        CHECK(!renderer.paused);
    }
    power.battery = true;
    g_app.job_kind = OWE_JOB_POSTER;
    g_app.job = (owed_async_job_t *)(uintptr_t)1;
    owed_app_on_job_done();
    CHECK(!g_app.job && !*g_app.fail_path && *g_app.poster_fail_path);
    power.battery = false;
    owed_app_on_policy_changed();
    CHECK(!*g_app.poster_fail_path && !strcmp(g_app.loaded_path, g_app.source_path));

    /* Escaping monitor names must not overrun the JSON buffer. */
    memset(covered_names, 1, sizeof(covered_names) - 1);
    for (int i = 127; i < 1023; i += 128) covered_names[i] = ',';
    sync_output_skips();
    CHECK(skip_sends == 0 && !*g_last_skip);
    strcpy(covered_names, "DP-1,HDMI-A-1");
    sync_output_skips();
    CHECK(skip_sends == 1 && !strcmp(g_last_skip, covered_names));
    /* A renderer that takes over after the shell gets the list again, also
     * when the list did not change. A warm renderer can keep an old list, so
     * an empty list is sent too. */
    g_app.engine = OWE_ENGINE_SHELL;
    sync_output_skips();
    CHECK(skip_sends == 1 && !g_skip_synced);
    g_app.engine = OWE_ENGINE_RENDERER;
    sync_output_skips();
    CHECK(skip_sends == 2 && g_skip_synced && !strcmp(g_last_skip, covered_names));
    g_app.engine = OWE_ENGINE_SHELL;
    sync_output_skips();
    covered_names[0] = '\0';
    g_app.engine = OWE_ENGINE_RENDERER;
    sync_output_skips();
    CHECK(skip_sends == 3 && !*g_last_skip && strstr(supervisor_last, "\"outputs\":[]"));
    sync_output_skips();
    CHECK(skip_sends == 3);
    /* A warm renderer loading behind the shell's still skips no output, so it
     * draws the frame that reports it ready, and gets the covered list once
     * it takes over (#45). */
    strcpy(covered_names, "DP-1");
    g_app.engine = OWE_ENGINE_SHELL;
    sync_output_skips();
    g_app.handoff_pending = true;
    sync_output_skips();
    CHECK(skip_sends == 4 && strstr(supervisor_last, "\"outputs\":[]"));
    g_app.handoff_pending = false;
    g_app.engine = OWE_ENGINE_RENDERER;
    sync_output_skips();
    CHECK(skip_sends == 5 && strstr(supervisor_last, "\"outputs\":[\"DP-1\"]"));
    covered_names[0] = '\0';
    sync_output_skips();
    CHECK(skip_sends == 6);
    /* A rejected source still is not mistaken for a failed generated poster. */
    power.battery = true;
    renderer.fail_load = true;
    shell_plugin_fail = true;
    g_app.shell_enabled = 0;
    strcpy(g_app.source_path, "/corrupt.png");
    strcpy(g_app.source_kind, "still");
    loads = renderer.loads;
    owed_app_on_policy_changed();
    CHECK(!strcmp(g_app.fail_path, g_app.source_path) && !*g_app.poster_fail_path);
    CHECK(renderer.loads == loads + 1);

    /* A one-shot intro owns the renderer, plays once, and hands the still back. */
    power.locked = false;
    power.sleeping = false;
    power.battery = false;
    hypr.locked = false;
    hypr.off = false;
    hypr.fullscreen = false;
    renderer.fail_start = false;
    renderer.fail_load = false;
    shell_plugin_fail = false;
    g_app.shell_retry_at_ms = 0;
    g_app.renderer_retry_at_ms = 0;
    g_app.engine = OWE_ENGINE_SHELL;
    g_app.shell_enabled = 1;
    shell_plugin_enabled = true;
    shell_plugin_calls = 0;
    renderer.starts = 0;
    /* The shell draws the still, so the renderer is stopped. */
    renderer.down = true;
    strcpy(supervisor_reply, "{\"status\":\"ok\"}");
    CHECK(owed_app_start_intro("/intro.mp4", true, false) == 0);
    CHECK(owed_app_intro_active());
    CHECK(strstr(supervisor_last, "\"once\":true") != NULL);
    CHECK(strstr(supervisor_last, "\"mute\":true") != NULL);
    CHECK(strstr(supervisor_last, "\"from\":\"/corrupt.png\"") != NULL);
    CHECK(g_app.engine == OWE_ENGINE_SHELL);
    CHECK(renderer.starts == 1);
    CHECK(shell_plugin_calls == 0 && shell_plugin_enabled);

    strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":false,\"error\":\"\",\"eof\":false,\"has_transition\":true,\"transition_busy\":false,\"transition_done\":false}");
    owed_app_poll_intro();
    CHECK(owed_app_intro_active());
    CHECK(g_app.engine == OWE_ENGINE_RENDERER);
    CHECK(shell_plugin_calls == 1 && !shell_plugin_enabled);
    CHECK(owed_app_start_intro("/other.mp4", true, false) != 0);
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true,\"error\":\"\",\"eof\":true,\"has_transition\":false,\"transition_busy\":false,\"transition_done\":false}");
    owed_app_poll_intro();
    CHECK(owed_app_intro_active() && g_app.intro_phase == OWE_INTRO_FINISHING);
    CHECK(strstr(supervisor_last, "\"cmd\":\"intro-finish\"") != NULL);
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true,\"error\":\"\",\"eof\":true,\"has_transition\":true,\"transition_busy\":false,\"transition_done\":true}");
    owed_app_poll_intro();
    CHECK(!owed_app_intro_active());
    CHECK(strcmp(owed_app_intro_result(), "ok") == 0);
    CHECK(g_app.engine == OWE_ENGINE_SHELL);
    CHECK(shell_plugin_calls == 2 && shell_plugin_enabled);

    /* Locking interrupts an intro and reports a non-ok result. */
    g_app.engine = OWE_ENGINE_SHELL;
    g_app.shell_enabled = 1;
    shell_plugin_calls = 0;
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true,\"error\":\"\",\"eof\":false}");
    CHECK(owed_app_start_intro("/intro.mp4", true, false) == 0);
    power.locked = true;
    owed_app_poll_intro();
    CHECK(!owed_app_intro_active());
    CHECK(strcmp(owed_app_intro_result(), "error") == 0);
    CHECK(g_app.engine == OWE_ENGINE_SHELL);
    power.locked = false;

    /* A fullscreen window, screensaver, and an explicit stop also interrupt. */
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true,\"error\":\"\",\"eof\":false}");
    CHECK(owed_app_start_intro("/intro.mp4", true, false) == 0);
    hypr.fullscreen = true;
    owed_app_poll_intro();
    CHECK(!owed_app_intro_active());
    hypr.fullscreen = false;
    CHECK(owed_app_start_intro("/intro.mp4", true, false) == 0);
    hypr.screensaver = true;
    owed_app_poll_intro();
    CHECK(!owed_app_intro_active());
    CHECK(owed_app_start_intro("/intro.mp4", true, false) != 0);
    hypr.screensaver = false;
    CHECK(owed_app_start_intro("/intro.mp4", true, false) == 0);
    owed_app_stop_intro("intro cancelled");
    CHECK(!owed_app_intro_active());
    CHECK(strcmp(owed_app_intro_result(), "error") == 0);

    /* A rejected renderer load leaves the shell drawing the still. */
    g_app.engine = OWE_ENGINE_SHELL;
    g_app.shell_enabled = 1;
    strcpy(supervisor_reply, "{\"status\":\"error\"}");
    CHECK(owed_app_start_intro("/intro.mp4", true, false) != 0);
    CHECK(!owed_app_intro_active());
    CHECK(g_app.engine == OWE_ENGINE_SHELL);
    strcpy(supervisor_reply, "{\"status\":\"ok\"}");
    CHECK(owed_app_start_intro("/intro.mp4", true, false) == 0);
    hypr.locked = true;
    owed_app_poll_intro();
    CHECK(!owed_app_intro_active() && g_app.engine == OWE_ENGINE_SHELL);
    hypr.locked = false;

    /* An intro that starts on its first frame prepares no still. The shell keeps its layer
     * until the renderer has drawn the intro's first frame, and the intro
     * still fades into the still at its end. */
    g_app.engine = OWE_ENGINE_SHELL;
    g_app.shell_enabled = 1;
    shell_plugin_enabled = true;
    shell_plugin_calls = 0;
    intro_show_calls = 0;
    renderer.down = true;
    strcpy(supervisor_reply, "{\"status\":\"ok\"}");
    CHECK(owed_app_start_intro("/intro.mp4", false, false) == 0);
    CHECK(strstr(supervisor_last, "\"once\":true") != NULL);
    CHECK(strstr(supervisor_last, "\"from\"") == NULL);
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":false,\"error\":\"\",\"eof\":false,\"has_transition\":false,\"transition_busy\":false,\"transition_done\":false}");
    owed_app_poll_intro();
    CHECK(owed_app_intro_active() && g_app.intro_phase == OWE_INTRO_PREPARING);
    CHECK(g_app.engine == OWE_ENGINE_SHELL && shell_plugin_calls == 0);
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true,\"error\":\"\",\"eof\":false,\"has_transition\":false,\"transition_busy\":false,\"transition_done\":false}");
    owed_app_poll_intro();
    CHECK(owed_app_intro_active() && g_app.intro_phase == OWE_INTRO_PLAYING);
    CHECK(g_app.engine == OWE_ENGINE_RENDERER);
    CHECK(shell_plugin_calls == 1 && !shell_plugin_enabled);
    CHECK(intro_show_calls == 0);
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true,\"error\":\"\",\"eof\":true,\"has_transition\":false,\"transition_busy\":false,\"transition_done\":false}");
    owed_app_poll_intro();
    CHECK(g_app.intro_phase == OWE_INTRO_FINISHING);
    CHECK(strstr(supervisor_last, "\"cmd\":\"intro-finish\"") != NULL);
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true,\"error\":\"\",\"eof\":true,\"has_transition\":true,\"transition_busy\":false,\"transition_done\":true}");
    owed_app_poll_intro();
    CHECK(!owed_app_intro_active() && strcmp(owed_app_intro_result(), "ok") == 0);
    CHECK(g_app.engine == OWE_ENGINE_SHELL && shell_plugin_enabled);

    /* A renderer covered by the shell restarts without preparing the target still. */
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"swaps\":12}");
    g_app.engine = OWE_ENGINE_SHELL;
    g_app.shell_enabled = 1;
    renderer.down = false;
    {
        int stops = renderer.stops;
        CHECK(owed_app_start_intro("/intro.mp4", false, false) == 0);
        CHECK(renderer.stops == stops + 1);
        CHECK(!g_app.intro_from_still);
        CHECK(strstr(supervisor_last, "\"from\"") == NULL);
        owed_app_stop_intro("intro cancelled");
    }
    g_app.engine = OWE_ENGINE_NONE;
    g_app.shell_enabled = -1;
    renderer.down = false;

    /* A renderer already on screen fades the intro in from its still rather
     * than clearing that still before the intro's first frame. */
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"swaps\":12}");
    CHECK(owed_app_start_intro("/intro.mp4", false, false) == 0);
    CHECK(strstr(supervisor_last, "\"from\":\"/corrupt.png\"") != NULL);
    CHECK(g_app.intro_from_still);
    owed_app_stop_intro("intro cancelled");

    /* A renderer left running by a shell handoff that failed at startup has
     * drawn nothing, so the intro still starts on its first frame, and the
     * handoff's retry delay does not refuse it. */
    g_app.engine = OWE_ENGINE_NONE;
    g_app.shell_enabled = -1;
    g_app.renderer_retry_at_ms = monotonic_ms() + 30000;
    renderer.starts = 0;
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"swaps\":0}");
    CHECK(owed_app_start_intro("/intro.mp4", false, false) == 0);
    CHECK(strstr(supervisor_last, "\"from\"") == NULL);
    CHECK(!g_app.intro_from_still && renderer.starts == 0);
    owed_app_stop_intro("intro cancelled");
    g_app.renderer_retry_at_ms = 0;

    /* A refresh that names the very still an intro started from leaves the
     * intro playing. A new file at the same path, as a theme switch can put
     * there, ends it. */
    {
        char still[] = "/tmp/owe-intro-still-XXXXXX.png";
        char next[] = "/tmp/owe-intro-next-XXXXXX.png";
        int fd = mkstemps(still, 4);
        CHECK(fd >= 0);
        close(fd);
        fd = mkstemps(next, 4);
        CHECK(fd >= 0);
        close(fd);
        g_app.engine = OWE_ENGINE_SHELL;
        g_app.shell_enabled = 1;
        renderer.down = true;
        snprintf(g_app.source_path, sizeof(g_app.source_path), "%s", still);
        strcpy(g_app.source_kind, "still");
        strcpy(supervisor_reply, "{\"status\":\"ok\"}");
        CHECK(owed_app_start_intro("/intro.mp4", true, false) == 0);
        CHECK(owed_app_intro_still_is(still));
        owed_app_on_background_changed(still);
        CHECK(owed_app_intro_active());
        CHECK(rename(next, still) == 0);
        CHECK(!owed_app_intro_still_is(still));
        owed_app_on_background_changed(still);
        CHECK(!owed_app_intro_active());
        unlink(still);
    }
    /* An expired poster cancels its load and restores the playable video. */
    g_app.engine = OWE_ENGINE_RENDERER;
    power.battery = true;
    strcpy(g_app.config.battery_mode, "poster");
    strcpy(g_app.source_path, "/video.mp4");
    strcpy(g_app.source_kind, "video");
    strcpy(g_app.loaded_path, "/poster.png");
    strcpy(g_app.loaded_kind, "still");
    strcpy(g_app.last_good_path, "/video.mp4");
    strcpy(g_app.last_good_kind, "video");
    strcpy(g_app.restore_path, "/video.mp4");
    strcpy(g_app.restore_kind, "video");
    g_app.fail_path[0] = g_app.poster_fail_path[0] = '\0';
    g_app.media_pending = true;
    g_app.media_ready = false;
    g_app.media_deadline_ms = monotonic_ms() - 1;
    loads = renderer.loads;
    check_media_ready();
    CHECK(strstr(supervisor_last, "cancel-load") != NULL);
    CHECK(!*g_app.fail_path && !strcmp(g_app.poster_fail_path, "/video.mp4"));
    CHECK(renderer.loads == loads + 1 && !strcmp(g_app.loaded_path, "/video.mp4"));
    CHECK(!g_app.media_ready && g_app.media_pending);
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"path\":\"/wrong.mp4\",\"kind\":\"video\",\"ready\":true}");
    check_media_ready();
    CHECK(!g_app.media_ready && g_app.media_pending);
    strcpy(supervisor_reply, "{\"status\":\"ok\",\"path\":\"/video.mp4\",\"kind\":\"video\",\"ready\":true}");
    check_media_ready();
    CHECK(g_app.media_ready && !g_app.media_pending);
    /* A staged copy consumes exactly its prepared clip. A changed file,
     * expired context, locked session or exposed renderer cannot reuse it. */
    {
        char staged[] = "/tmp/owe-prepared-stage-XXXXXX";
        char published[sizeof(staged) + 8], prepared[sizeof(published) + 16];
        char copy[] = "/tmp/owe-prepared-copy-XXXXXX";
        CHECK(mkdtemp(staged));
        snprintf(prepared, sizeof(prepared), "%s/intro.mp4", staged);
        int a = open(prepared, O_CREAT | O_RDWR, 0600), b = mkstemp(copy);
        CHECK(a >= 0 && b >= 0);
        CHECK(write(a, "clip-a", 6) == 6 && write(b, "clip-a", 6) == 6);
        close(a); close(b);
        power.locked = power.sleeping = false;
        hypr.locked = false;
        g_app.engine = OWE_ENGINE_SHELL;
        g_app.shell_enabled = 1;
        g_app.renderer_retry_at_ms = 0;
        renderer.down = false;
        strcpy(g_app.source_kind, "still");
        strcpy(supervisor_reply, "{\"status\":\"ok\"}");
        /* Startup may decode while the initial shell handoff is pending,
         * but never bypass lock/sleep policy or warm an exposed renderer. */
        g_app.engine = OWE_ENGINE_NONE;
        g_app.shell_enabled = -1;
        CHECK(owed_app_prepare_intro(prepared) != 0);
        power.locked = true;
        CHECK(prepare_intro(prepared, true) != 0);
        power.locked = false;
        power.sleeping = true;
        CHECK(prepare_intro(prepared, true) != 0);
        power.sleeping = false;
        hypr.locked = true;
        CHECK(prepare_intro(prepared, true) != 0);
        hypr.locked = false;
        CHECK(prepare_intro(prepared, true) == 0);
        CHECK(g_app.engine == OWE_ENGINE_NONE && g_app.shell_enabled == -1);
        CHECK(g_app.intro_prepared && !g_app.intro_active);
        /* A prepared login intro leaves the still with the shell until the
         * prepared clip is gone, here released by a lock. */
        shell_plugin_calls = 0;
        g_app.login_intro_until_ms = monotonic_ms() + LOGIN_INTRO_WAIT_MS;
        owed_app_apply_policy();
        CHECK(g_app.engine == OWE_ENGINE_NONE && shell_plugin_calls == 0);
        hypr.locked = true;
        {
            int stops = renderer.stops;
            process_shell_handoff();
            CHECK(renderer.stops == stops + 1);
        }
        hypr.locked = false;
        CHECK(!g_app.intro_prepared);
        renderer.down = true;
        owed_app_apply_policy();
        renderer.down = false;
        CHECK(g_app.engine == OWE_ENGINE_SHELL && shell_plugin_calls == 1 && !g_app.login_intro_until_ms);
        g_app.engine = OWE_ENGINE_NONE;
        g_app.shell_enabled = -1;
        CHECK(prepare_intro(prepared, true) == 0);
        /* A refresh to another still, which clears source_path first, and a
         * renderer lost before the request each end the wait with a handoff. */
        strcpy(g_app.source_path, "/still.png");
        strcpy(g_app.login_intro_still, "/still.png");
        g_app.login_intro_until_ms = monotonic_ms() + LOGIN_INTRO_WAIT_MS;
        shell_plugin_calls = 0;
        g_app.source_path[0] = '\0';
        owed_app_on_background_changed("/still.png");
        CHECK(g_app.engine == OWE_ENGINE_NONE && g_app.intro_prepared && shell_plugin_calls == 0);
        g_app.source_path[0] = '\0';
        owed_app_on_background_changed("/other.png");
        CHECK(g_app.engine == OWE_ENGINE_SHELL && !g_app.intro_prepared && !g_app.login_intro_until_ms);
        CHECK(shell_plugin_calls == 1 && shell_plugin_enabled);
        g_app.engine = OWE_ENGINE_NONE;
        g_app.shell_enabled = -1;
        CHECK(prepare_intro(prepared, true) == 0);
        g_app.login_intro_until_ms = monotonic_ms() + LOGIN_INTRO_WAIT_MS;
        renderer.down = true;
        owed_app_apply_policy();
        CHECK(g_app.engine == OWE_ENGINE_SHELL && !g_app.login_intro_until_ms);
        renderer.down = false;
        g_app.engine = OWE_ENGINE_NONE;
        g_app.shell_enabled = -1;
        CHECK(prepare_intro(prepared, true) == 0);
        /* Asked for, the login intro first lets the shell go, then resumes
         * the prepared decoder, with nothing sent to the renderer between. */
        g_app.login_intro_until_ms = monotonic_ms() + LOGIN_INTRO_WAIT_MS;
        shell_plugin_calls = 0;
        supervisor_last[0] = '\0';
        CHECK(owed_app_start_intro(prepared, false, false) == 0);
        CHECK(supervisor_last[0] == '\0' && shell_plugin_calls == 0 && !g_app.login_intro_until_ms);
        owed_app_poll_intro();
        CHECK(shell_plugin_calls == 1 && !shell_plugin_enabled && g_app.engine == OWE_ENGINE_RENDERER);
        CHECK(strstr(supervisor_last, "intro-start") != NULL);
        owed_app_stop_intro("intro cancelled");
        g_app.engine = OWE_ENGINE_NONE;
        g_app.shell_enabled = -1;
        CHECK(prepare_intro(prepared, true) == 0);
        /* Held, it shows its first frame paused once the shell lets go, and
         * plays only when asked: the cover lifts onto its first frame. */
        g_app.login_intro_until_ms = monotonic_ms() + LOGIN_INTRO_WAIT_MS;
        supervisor_last[0] = '\0';
        CHECK(owed_app_start_intro(prepared, false, true) == 0);
        owed_app_poll_intro();
        CHECK(strstr(supervisor_last, "intro-hold") != NULL && g_app.intro_hold);
        strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true}");
        owed_app_poll_intro();
        CHECK(g_app.intro_phase == OWE_INTRO_PLAYING && g_app.intro_hold && g_app.intro_hold_until_ms > 0);
        supervisor_last[0] = '\0';
        owed_app_poll_intro();
        CHECK(strstr(supervisor_last, "intro-start") == NULL);
        CHECK(owed_app_play_intro() == 0 && !g_app.intro_hold);
        CHECK(strstr(supervisor_last, "intro-start") != NULL);
        CHECK(owed_app_play_intro() == 1); /* only once */
        /* Nobody asks: it plays on its own. */
        owed_app_stop_intro("intro cancelled");
        g_app.engine = OWE_ENGINE_NONE;
        g_app.shell_enabled = -1;
        strcpy(supervisor_reply, "{\"status\":\"ok\"}");
        CHECK(prepare_intro(prepared, true) == 0);
        g_app.login_intro_until_ms = monotonic_ms() + LOGIN_INTRO_WAIT_MS;
        CHECK(owed_app_start_intro(prepared, false, true) == 0);
        owed_app_poll_intro();
        strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true}");
        owed_app_poll_intro();
        g_app.intro_hold_until_ms = monotonic_ms() - 1;
        supervisor_last[0] = '\0';
        owed_app_poll_intro();
        CHECK(!g_app.intro_hold && strstr(supervisor_last, "intro-start") != NULL);
        /* Asked to play before the shell has let go, it starts as the
         * release finishes and never holds. */
        owed_app_stop_intro("intro cancelled");
        g_app.engine = OWE_ENGINE_NONE;
        g_app.shell_enabled = -1;
        strcpy(supervisor_reply, "{\"status\":\"ok\"}");
        CHECK(prepare_intro(prepared, true) == 0);
        g_app.login_intro_until_ms = monotonic_ms() + LOGIN_INTRO_WAIT_MS;
        CHECK(owed_app_start_intro(prepared, false, true) == 0);
        CHECK(owed_app_play_intro() == 0 && !g_app.intro_hold);
        supervisor_last[0] = '\0';
        owed_app_poll_intro();
        CHECK(strstr(supervisor_last, "intro-start") != NULL && strstr(supervisor_last, "intro-hold") == NULL);
        strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true}");
        owed_app_poll_intro();
        CHECK(!g_app.intro_hold && !g_app.intro_hold_until_ms);
        /* Stopped while held, nothing plays it afterwards. */
        owed_app_stop_intro("intro cancelled");
        g_app.engine = OWE_ENGINE_NONE;
        g_app.shell_enabled = -1;
        strcpy(supervisor_reply, "{\"status\":\"ok\"}");
        CHECK(prepare_intro(prepared, true) == 0);
        g_app.login_intro_until_ms = monotonic_ms() + LOGIN_INTRO_WAIT_MS;
        CHECK(owed_app_start_intro(prepared, false, true) == 0);
        owed_app_poll_intro();
        strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true}");
        owed_app_poll_intro();
        CHECK(g_app.intro_hold);
        owed_app_stop_intro("intro cancelled");
        CHECK(!g_app.intro_active && !g_app.intro_hold && !g_app.intro_hold_until_ms);
        supervisor_last[0] = '\0';
        CHECK(owed_app_play_intro() == 1);
        owed_app_poll_intro();
        CHECK(supervisor_last[0] == '\0');
        owed_app_stop_intro("intro cancelled");
        g_app.engine = OWE_ENGINE_NONE;
        g_app.shell_enabled = -1;
        strcpy(supervisor_reply, "{\"status\":\"ok\"}");
        CHECK(prepare_intro(prepared, true) == 0);
        CHECK(switch_to_shell() == 0);
        CHECK(g_app.intro_prepared);
        CHECK(owed_app_prepare_intro(prepared) == 0);
        CHECK(g_app.intro_prepared && strstr(supervisor_last, "\"prepare\":true"));
        CHECK(prepared_intro_matches(copy));
        snprintf(published, sizeof(published), "%s.live", staged);
        CHECK(rename(staged, published) == 0);
        snprintf(prepared, sizeof(prepared), "%s/intro.mp4", published);
        CHECK(prepared_intro_matches(prepared));
        CHECK(owed_app_prepare_intro(copy) == 0); /* no second load */
        CHECK(owed_app_start_intro(copy, false, false) == 0);
        CHECK(strstr(supervisor_last, "intro-start") && g_app.intro_prepared);
        strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":true}");
        owed_app_poll_intro();
        CHECK(!g_app.intro_prepared);
        strcpy(supervisor_reply, "{\"status\":\"ok\"}");
        owed_app_stop_intro("intro cancelled");
        CHECK(owed_app_prepare_intro(prepared) == 0);
        b = open(copy, O_WRONLY);
        CHECK(b >= 0 && write(b, "clip-b", 6) == 6);
        close(b);
        CHECK(!prepared_intro_matches(copy));
        a = open(prepared, O_WRONLY);
        CHECK(a >= 0 && write(a, "clip-c", 6) == 6);
        /* Fast writes can share a timestamp on the builder filesystem.
         * Advance mtime explicitly to exercise prepared-file invalidation. */
        struct timespec changed_times[2] = {
            { .tv_nsec = UTIME_OMIT },
            { .tv_sec = g_app.intro_prepared_mtime.tv_sec + 1 }
        };
        CHECK(futimens(a, changed_times) == 0);
        close(a);
        CHECK(!prepared_intro_matches(prepared));
        clear_prepared_intro();
        CHECK(owed_app_prepare_intro(copy) == 0);
        g_app.renderer_warm_until_ms = monotonic_ms() - 1;
        {
            int stops = renderer.stops;
            process_shell_handoff();
            CHECK(!g_app.intro_prepared && renderer.stops == stops + 1);
        }
        power.locked = true;
        CHECK(owed_app_prepare_intro(copy) != 0);
        power.locked = false;
        CHECK(owed_app_prepare_intro(copy) == 0);
        hypr.locked = true;
        {
            int stops = renderer.stops;
            process_shell_handoff();
            CHECK(!g_app.intro_prepared && renderer.stops == stops + 1);
        }
        CHECK(owed_app_prepare_intro(copy) != 0);
        hypr.locked = false;
        g_app.engine = OWE_ENGINE_RENDERER;
        CHECK(owed_app_prepare_intro(copy) != 0);
        unlink(prepared); unlink(copy); rmdir(published);
    }
    /* A still holds the renderer for two seconds so the shell can take the
     * surface over. A video set inside that window must not be parked: the
     * park drops the load, the ready timeout reports the video failed, and
     * the still stays on screen. */
    power.locked = false;
    power.sleeping = false;
    power.battery = false;
    hypr.locked = false;
    g_app.intro_active = 0;
    g_app.job = NULL;
    g_app.engine = OWE_ENGINE_SHELL;
    g_app.shell_enabled = 1;
    g_app.handoff_pending = false;
    g_app.renderer_warm_until_ms = 0;
    g_app.renderer_retry_at_ms = 0;
    renderer.down = false;
    strcpy(supervisor_reply, "{\"status\":\"ok\"}");
    g_app.shell_stop_at_ms = monotonic_ms() - 1;
    process_shell_handoff();
    CHECK(strstr(supervisor_last, "\"cmd\":\"park\"") != NULL);
    CHECK(g_app.shell_stop_at_ms == 0);

    strcpy(g_app.source_path, "/return.mp4");
    strcpy(g_app.source_kind, "video");
    g_app.fail_path[0] = '\0';
    g_app.poster_fail_path[0] = '\0';
    g_app.loaded_path[0] = '\0';
    g_app.loaded_kind[0] = '\0';
    g_app.engine = OWE_ENGINE_SHELL;
    g_app.shell_enabled = 1;
    g_app.handoff_pending = false;
    g_app.intro_active = 0;
    g_app.shell_stop_at_ms = monotonic_ms() + 2000;
    owed_app_apply_policy();
    CHECK(g_app.handoff_pending);
    CHECK(g_app.shell_stop_at_ms == 0);
    CHECK(!strcmp(g_app.loaded_path, "/return.mp4"));
    g_app.shell_stop_at_ms = monotonic_ms() - 1;
    supervisor_last[0] = '\0';
    {
        int stops = renderer.stops;
        process_shell_handoff();
        CHECK(g_app.handoff_pending);
        CHECK(supervisor_last[0] == '\0' || strstr(supervisor_last, "\"cmd\":\"park\"") == NULL);
        CHECK(renderer.stops == stops);
        CHECK(!strcmp(g_app.loaded_path, "/return.mp4"));
    }

    /* With every screen off the renderer draws no first frame, so that video
     * waits for a screen instead of running out of time (#82). The daemon
     * wakes only for its tick meanwhile, and the end of the renderer's warm
     * time leaves the load alone. */
    {
        int stops = renderer.stops;
        int64_t now = monotonic_ms();
        strcpy(supervisor_reply, "{\"status\":\"ok\",\"ready\":false,\"error\":\"\"}");
        hypr.off = true;
        g_app.media_deadline_ms = now - 1;
        g_app.renderer_warm_until_ms = now - 1;
        check_media_ready();
        process_shell_handoff();
        CHECK(g_app.handoff_pending && !*g_app.fail_path && renderer.stops == stops);
        CHECK(daemon_poll_timeout_ms(now, now, false, false) == 2000);
        /* Once a screen is on, the video gets a full fresh deadline to start,
         * even if the previous deadline had already expired while off. */
        hypr.off = false;
        g_app.media_deadline_ms = now - 1;
        check_media_ready();
        CHECK(g_app.handoff_pending && !*g_app.fail_path);
        CHECK(g_app.media_deadline_ms >= monotonic_ms() + MEDIA_READY_TIMEOUT_MS - 100);
        CHECK(daemon_poll_timeout_ms(now, now, false, false) == 5);
        g_app.media_deadline_ms = now - 1;
        check_media_ready();
        CHECK(!g_app.handoff_pending && !strcmp(g_app.fail_path, "/return.mp4"));
    }

    /* A rejected load has no first frame to wait for. */
    {
        int stops = renderer.stops;
        renderer.fail_load = true;
        g_app.renderer_warm_until_ms = monotonic_ms() - 1;
        owed_app_on_background_changed("/rejected.mp4");
        renderer.fail_load = false;
        CHECK(!strcmp(g_app.fail_path, "/rejected.mp4"));
        process_shell_handoff();
        CHECK(renderer.stops == stops + 1);
    }

    /* A warm request whose renderer needed longer than the start wait. When
     * its socket appears, the shell still keeps the still, so the renderer
     * gets a warm time and stops when the session locks. */
    strcpy(g_app.source_path, "/still.png");
    strcpy(g_app.source_kind, "still");
    g_app.handoff_pending = false;
    g_app.engine = OWE_ENGINE_SHELL;
    g_app.shell_enabled = 1;
    g_app.shell_stop_at_ms = 0;
    g_app.renderer_warm_until_ms = 0;
    g_app.renderer_retry_at_ms = monotonic_ms() + 30000;
    renderer.late_ready = true;
    poll_late_renderer();
    CHECK(g_app.renderer_retry_at_ms == 0);
    CHECK(g_app.renderer_warm_until_ms > monotonic_ms());
    {
        int stops = renderer.stops;
        hypr.locked = true;
        process_shell_handoff();
        CHECK(renderer.stops == stops + 1 && g_app.renderer_warm_until_ms == 0);
        hypr.locked = false;
    }
    /* A late renderer that a video takes gets no warm time. */
    strcpy(g_app.source_path, "/late.mp4");
    strcpy(g_app.source_kind, "video");
    g_app.loaded_path[0] = '\0';
    g_app.renderer_retry_at_ms = monotonic_ms() + 30000;
    renderer.late_ready = true;
    poll_late_renderer();
    CHECK(g_app.handoff_pending && !strcmp(g_app.loaded_path, "/late.mp4"));
    CHECK(g_app.renderer_warm_until_ms == 0);

    /* A shell that takes neither the still nor a suspend, after the startup
     * wait: the renderer still draws the still. A suspend that runs late
     * then reveals that still instead of an empty background. */
    strcpy(g_app.source_path, "/fallback.png");
    strcpy(g_app.source_kind, "still");
    g_app.handoff_pending = false;
    g_app.engine = OWE_ENGINE_NONE;
    g_app.shell_enabled = -1;
    g_app.shell_start_until_ms = 0;
    g_app.shell_retry_at_ms = 0;
    g_app.renderer_retry_at_ms = 0;
    g_app.loaded_path[0] = '\0';
    g_app.loaded_kind[0] = '\0';
    renderer.down = false;
    renderer.fail_load = false;
    renderer.fail_start = false;
    shell_plugin_fail = true;
    {
        int loads = renderer.loads;
        int calls = shell_plugin_calls;
        owed_app_apply_policy();
        CHECK(g_app.engine == OWE_ENGINE_RENDERER && g_app.shell_enabled == -1);
        CHECK(renderer.loads == loads + 1 && !strcmp(g_app.loaded_path, "/fallback.png"));
        CHECK(shell_plugin_calls == calls + 2 && g_app.shell_retry_at_ms > monotonic_ms());
        /* The shell handoff waits for its retry time. */
        owed_app_apply_policy();
        CHECK(shell_plugin_calls == calls + 2 && renderer.loads == loads + 1);
        /* A video must not play under a shell that was never suspended. */
        strcpy(g_app.source_path, "/after-fallback.mp4");
        strcpy(g_app.source_kind, "video");
        g_app.shell_retry_at_ms = 0;
        owed_app_apply_policy();
        CHECK(renderer.loads == loads + 1 && g_app.renderer_retry_at_ms > monotonic_ms());
        CHECK(!shell_plugin_enabled && g_app.shell_enabled == -1);
        shell_plugin_fail = false;
        g_app.renderer_retry_at_ms = 0;
        owed_app_apply_policy();
        CHECK(g_app.engine == OWE_ENGINE_RENDERER && g_app.shell_enabled == 0);
        CHECK(renderer.loads == loads + 2 && !strcmp(g_app.loaded_path, "/after-fallback.mp4"));
    }

    /* Idle poll timeout: an idle shell still with no renderer and live event
     * fds must sleep indefinitely (-1) instead of waking on a fixed timer. */
    {
        int64_t now = 100000;
        strcpy(g_app.source_path, "/idle.webp");
        strcpy(g_app.source_kind, "still");
        g_app.engine = OWE_ENGINE_SHELL;
        g_app.shell_enabled = 1;
        g_app.handoff_pending = false;
        g_app.transition_release_pending = false;
        g_app.media_pending = false;
        g_app.intro_active = 0;
        g_app.shell_stop_at_ms = 0;
        g_app.shell_retry_at_ms = 0;
        g_app.renderer_retry_at_ms = 0;
        g_app.renderer_warm_until_ms = 0;
        g_app.login_intro_until_ms = 0;
        g_app.shell_start_until_ms = 0;
        g_app.loop_path[0] = '\0';
        g_app.loop_still[0] = '\0';
        g_app.loop_failed[0] = '\0';
        g_app.loop_at_ms = 0;
        renderer.down = true;
        renderer.late_ready = false;
        hypr.event_fd = 10;
        power.fd = 11;
        power.battery = false;
        CHECK(daemon_poll_timeout_ms(now, 0, false, false) == -1);

        /* Stale renderer_retry_at_ms while on a still must not spin poll(0). */
        g_app.renderer_retry_at_ms = now - 5000;
        CHECK(daemon_poll_timeout_ms(now, 0, false, false) == -1);
        g_app.renderer_retry_at_ms = 0;

        /* Connected IPC client bounds timeout for idle client expiry. */
        CHECK(daemon_poll_timeout_ms(now, 0, false, true) == 1000);

        /* Theme loop delay follows [loops] mode: auto wakes on AC only,
         * on wakes on battery too, and off stays asleep even on AC. */
        strcpy(g_app.loop_path, "/loop.mp4");
        g_app.loop_at_ms = now + 750;
        CHECK(daemon_poll_timeout_ms(now, 0, false, false) == 750);
        power.battery = true;
        CHECK(daemon_poll_timeout_ms(now, 0, false, false) == -1);
        strcpy(g_app.config.loops_mode, "on");
        CHECK(daemon_poll_timeout_ms(now, 0, false, false) == 750);
        power.battery = false;
        strcpy(g_app.config.loops_mode, "off");
        CHECK(daemon_poll_timeout_ms(now, 0, false, false) == -1);

        /* process_theme_loop respects [loops] mode across battery and AC. */
        g_app.loop_at_ms = monotonic_ms() - 1;
        strcpy(g_app.source_path, "/still.png");
        strcpy(g_app.source_kind, "still");
        g_app.loop_still[0] = '\0';
        g_app.loop_failed[0] = '\0';
        strcpy(g_app.config.loops_mode, "auto");
        power.battery = true;
        process_theme_loop();
        CHECK(strcmp(g_app.source_path, "/still.png") == 0 && !*g_app.loop_still);
        strcpy(g_app.config.loops_mode, "on");
        process_theme_loop();
        CHECK(strcmp(g_app.source_path, "/loop.mp4") == 0 &&
              strcmp(g_app.loop_still, "/still.png") == 0 &&
              !owed_policy_should_pause(g_app.policy) &&
              !owed_policy_should_poster(g_app.policy));
        power.battery = false;
        strcpy(g_app.config.loops_mode, "off");
        process_theme_loop();
        CHECK(strcmp(g_app.source_path, "/still.png") == 0 && !*g_app.loop_still);
        strcpy(g_app.config.loops_mode, "auto");
        g_app.loop_path[0] = '\0';
        g_app.engine = OWE_ENGINE_SHELL;
        g_app.handoff_pending = false;
        g_app.shell_stop_at_ms = 0;
        renderer.down = true;

        /* One-shot shell stop and warm deadlines wake at the exact deadline. */
        g_app.shell_stop_at_ms = now + 1200;
        CHECK(daemon_poll_timeout_ms(now, 0, false, false) == 1200);
        g_app.shell_stop_at_ms = 0;

        /* Disconnected Hyprland or power bus falls back to reconnect timers. */
        hypr.event_fd = -1;
        CHECK(daemon_poll_timeout_ms(now, now - 500, false, false) == 1500);
        hypr.event_fd = 10;
        power.fd = -1;
        power.retry_at = now + 12000;
        CHECK(daemon_poll_timeout_ms(now, 0, false, false) == 12000);
        power.fd = 11;

        /* Active renderer keeps the 2000 ms monitor/blocklist tick. */
        renderer.down = false;
        g_app.engine = OWE_ENGINE_RENDERER;
        CHECK(daemon_poll_timeout_ms(now, now - 400, false, false) == 1600);

        /* Idle on-demand monitor refresh runs only when periodic ticks are off. */
        hypr.monitor_refreshes = 0;
        owed_app_refresh_monitors_if_idle();
        CHECK(hypr.monitor_refreshes == 0);
        g_app.engine = OWE_ENGINE_SHELL;
        renderer.down = true;
        owed_app_refresh_monitors_if_idle();
        CHECK(hypr.monitor_refreshes == 1);

        /* Waiting to retry a busy shell during intro handoff sleeps until the
         * retry deadline instead of spinning at 5 ms. */
        g_app.intro_active = 1;
        g_app.intro_phase = OWE_INTRO_PREPARING;
        g_app.intro_handoff_retry_at_ms = now + 800;
        CHECK(daemon_poll_timeout_ms(now, 0, false, false) == 800);
        g_app.intro_handoff_retry_at_ms = 0;
        CHECK(daemon_poll_timeout_ms(now, 0, false, false) == 5);
        g_app.intro_active = 0;
        g_app.intro_phase = OWE_INTRO_IDLE;
    }

    /* Video downscaling policy, hotplug re-evaluation, cancellation, and fallbacks. */
    {
        owe_config_defaults(&g_app.config);
        g_app.engine = OWE_ENGINE_SHELL;
        g_app.shell_enabled = 1;
        g_app.handoff_pending = false;
        g_app.media_pending = false;
        g_app.media_ready = false;
        g_app.loaded_path[0] = '\0';
        g_app.loaded_kind[0] = '\0';
        g_app.fail_path[0] = '\0';
        g_app.poster_fail_path[0] = '\0';
        g_app.render_max_w = 0;
        g_app.render_max_h = 0;
        clear_video_checked();
        cancel_job();
        power.battery = false;
        power.locked = false;
        power.sleeping = false;
        hypr.locked = false;
        hypr.off = false;
        hypr.fullscreen = false;
        hypr.max_w = 1920;
        hypr.max_h = 1080;
        renderer.down = true;
        renderer.fail_start = false;
        renderer.fail_load = false;
        shell_plugin_fail = false;
        video_cache_ready = false;
        video_cache_ready_path[0] = '\0';
        video_job_starts = 0;
        video_job_frees = 0;
        video_job_spawn_ok = true;

        /* Cold cache while shell owns the still: starts async video job without
         * spawning the renderer yet. */
        int starts_before = renderer.starts;
        set_source("/themes/ristretto/0-launch.mp4", OWE_KIND_VIDEO);
        CHECK(g_app.job != NULL && g_app.job_kind == OWE_JOB_VIDEO);
        CHECK(video_job_starts == 1 && video_job_last_w == 1920 && video_job_last_h == 1080);
        CHECK(renderer.starts == starts_before && g_app.engine == OWE_ENGINE_SHELL);

        /* Output hotplug mid-transcode cancels the obsolete job and starts one
         * for the new resolution. */
        hypr.max_w = 2560;
        hypr.max_h = 1600;
        owed_app_on_policy_changed();
        CHECK(video_job_frees == 1 && video_job_starts == 2);
        CHECK(video_job_last_w == 2560 && video_job_last_h == 1600);

        /* When the worker finishes with a cached file, the renderer starts and
         * loads the cached downscaled copy (not the raw 4K source). */
        snprintf(video_cache_ready_path, sizeof(video_cache_ready_path), "/cache/video-18-2560x1600.mp4");
        snprintf(video_job_result_out, sizeof(video_job_result_out), "%s", video_cache_ready_path);
        video_cache_ready = true;
        video_job_result_ok = 1;
        video_job_result_passthrough = false;
        owed_app_on_job_done();
        CHECK(g_app.job == NULL && renderer.starts == starts_before + 1);
        CHECK(strcmp(g_app.loaded_path, "/cache/video-18-2560x1600.mp4") == 0);
        g_app.engine = OWE_ENGINE_RENDERER;
        g_app.shell_enabled = 0;
        g_app.handoff_pending = false;

        /* Plugging in a 4K monitor re-evaluates the original source while the
         * cached copy stays playing, and passthrough swaps back to the original. */
        hypr.max_w = 3840;
        hypr.max_h = 2160;
        owed_app_on_policy_changed();
        CHECK(g_app.job != NULL && g_app.job_kind == OWE_JOB_VIDEO);
        CHECK(video_job_last_w == 3840 && video_job_last_h == 2160);
        CHECK(strcmp(g_app.loaded_path, "/cache/video-18-2560x1600.mp4") == 0);
        video_job_result_ok = 1;
        video_job_result_passthrough = true;
        snprintf(video_job_result_out, sizeof(video_job_result_out), "%s", g_app.source_path);
        owed_app_on_job_done();
        CHECK(g_app.job == NULL);
        CHECK(strcmp(g_app.loaded_path, "/themes/ristretto/0-launch.mp4") == 0);

        /* Unplugging back to 2560x1600 hits the existing cache immediately
         * without starting a new worker job. */
        int jobs_before_hit = video_job_starts;
        hypr.max_w = 2560;
        hypr.max_h = 1600;
        owed_app_on_policy_changed();
        CHECK(g_app.job == NULL && video_job_starts == jobs_before_hit);
        CHECK(strcmp(g_app.loaded_path, "/cache/video-18-2560x1600.mp4") == 0);

        /* Failed video downscale does not poison fail_path; falls back to the
         * original source and does not retry-loop. */
        video_cache_ready = false;
        hypr.max_w = 1920;
        hypr.max_h = 1080;
        int jobs_before_fail = video_job_starts;
        owed_app_on_policy_changed();
        CHECK(g_app.job != NULL && video_job_starts == jobs_before_fail + 1);
        video_job_result_ok = 0;
        video_job_result_passthrough = false;
        owed_app_on_job_done();
        CHECK(g_app.job == NULL && !*g_app.fail_path);
        CHECK(strcmp(g_app.loaded_path, "/themes/ristretto/0-launch.mp4") == 0);
        owed_app_apply_policy();
        CHECK(video_job_starts == jobs_before_fail + 1);

        /* Config video_max_width/height narrows the effective cap below output size. */
        g_app.config.video_max_width = 1280;
        g_app.config.video_max_height = 720;
        owed_app_on_config_reloaded();
        CHECK(g_app.job != NULL && video_job_last_w == 1280 && video_job_last_h == 720);

        /* Wallpaper change mid-transcode cancels the running video job. */
        int frees_before = video_job_frees;
        set_source("/other/still.png", OWE_KIND_STILL);
        CHECK(g_app.job == NULL && video_job_frees == frees_before + 1);

        /* video_downscale = false bypasses video jobs completely. */
        g_app.config.video_downscale = false;
        int jobs_disabled = video_job_starts;
        set_source("/themes/ristretto/0-launch.mp4", OWE_KIND_VIDEO);
        CHECK(g_app.job == NULL && video_job_starts == jobs_disabled);
        CHECK(strcmp(g_app.loaded_path, "/themes/ristretto/0-launch.mp4") == 0);

        /* Without Hyprland and with default video_max_width/height = 0, owed
         * must query owe-render's output dimensions BEFORE loading the first
         * video so an oversized clip is never decoded at full resolution. */
        g_app.config.video_downscale = true;
        g_app.config.video_max_width = 0;
        g_app.config.video_max_height = 0;
        hypr.max_w = 0;
        hypr.max_h = 0;
        g_app.render_max_w = 0;
        g_app.render_max_h = 0;
        g_app.engine = OWE_ENGINE_NONE;
        g_app.shell_enabled = -1;
        g_app.handoff_pending = false;
        g_app.media_pending = false;
        g_app.media_ready = false;
        g_app.loaded_path[0] = '\0';
        g_app.loaded_kind[0] = '\0';
        renderer.down = true;
        renderer.late_ready = false;
        snprintf(supervisor_reply, sizeof(supervisor_reply),
                 "{\"status\":\"ok\",\"ready\":false,\"error\":\"\","
                 "\"max_width\":1920,\"max_height\":1080}");
        {
            int starts_before_probe = renderer.starts;
            int loads_before_probe = renderer.loads;
            set_source("/themes/ristretto/0-launch.mp4", OWE_KIND_VIDEO);
            CHECK(renderer.starts == starts_before_probe + 1);
            CHECK(renderer.loads == loads_before_probe && !g_app.media_pending);
            CHECK(g_app.render_max_w == 1920 && g_app.render_max_h == 1080);
            CHECK(g_app.job != NULL && g_app.job_kind == OWE_JOB_VIDEO);
            CHECK(video_job_last_w == 1920 && video_job_last_h == 1080);

            snprintf(video_cache_ready_path, sizeof(video_cache_ready_path),
                     "/cache/video-18-1920x1080.mp4");
            snprintf(video_job_result_out, sizeof(video_job_result_out),
                     "%s", video_cache_ready_path);
            video_cache_ready = true;
            video_job_result_ok = 1;
            video_job_result_passthrough = false;
            owed_app_on_job_done();
            CHECK(g_app.job == NULL && g_app.engine == OWE_ENGINE_RENDERER);
            CHECK(renderer.loads == loads_before_probe + 1);
            CHECK(strcmp(g_app.loaded_path, "/cache/video-18-1920x1080.mp4") == 0);
        }

        /* When switching from a shell-owned still without Hyprland, probing
         * the renderer keeps the shell's still visible, avoids a full-size
         * load, and arms the warm timer so returning to a still stops it. */
        g_app.engine = OWE_ENGINE_SHELL;
        g_app.shell_enabled = 1;
        g_app.handoff_pending = false;
        g_app.media_pending = false;
        g_app.media_ready = false;
        g_app.loaded_path[0] = '\0';
        g_app.loaded_kind[0] = '\0';
        g_app.render_max_w = 0;
        g_app.render_max_h = 0;
        g_app.renderer_warm_until_ms = 0;
        renderer.down = true;
        video_cache_ready = false;
        {
            int loads_before_shell_probe = renderer.loads;
            set_source("/themes/ristretto/0-launch.mp4", OWE_KIND_VIDEO);
            CHECK(g_app.job != NULL && video_job_last_w == 1920 && video_job_last_h == 1080);
            CHECK(renderer.loads == loads_before_shell_probe && !g_app.handoff_pending);
            CHECK(g_app.engine == OWE_ENGINE_SHELL && g_app.renderer_warm_until_ms > monotonic_ms());
            int stops_before = renderer.stops;
            set_source("/themes/ristretto/still.png", OWE_KIND_STILL);
            CHECK(g_app.job == NULL && g_app.engine == OWE_ENGINE_SHELL);
            g_app.renderer_warm_until_ms = monotonic_ms() - 1;
            process_shell_handoff();
            CHECK(renderer.stops == stops_before + 1 && g_app.renderer_warm_until_ms == 0);
        }

        /* A slow-starting renderer during the output probe must wait without
         * calling load or poisoning fail_path. */
        g_app.engine = OWE_ENGINE_NONE;
        g_app.shell_enabled = -1;
        g_app.render_max_w = 0;
        g_app.render_max_h = 0;
        g_app.loaded_path[0] = '\0';
        g_app.loaded_kind[0] = '\0';
        renderer.down = false;
        renderer.late_ready = true;
        {
            int loads_before_late = renderer.loads;
            set_source("/themes/ristretto/0-launch.mp4", OWE_KIND_VIDEO);
            CHECK(g_app.job == NULL && renderer.loads == loads_before_late && !*g_app.fail_path);
            renderer.late_ready = false;
        }

        /* When the renderer reports 0x0 outputs initially (e.g., headless),
         * playback does not stall and does not spam status on repeated policy
         * passes; once an output appears, downscaling starts immediately. */
        g_app.engine = OWE_ENGINE_RENDERER;
        g_app.shell_enabled = 0;
        g_app.media_pending = false;
        g_app.media_ready = false;
        g_app.loaded_path[0] = '\0';
        g_app.loaded_kind[0] = '\0';
        g_app.render_max_w = 0;
        g_app.render_max_h = 0;
        renderer.down = false;
        snprintf(supervisor_reply, sizeof(supervisor_reply),
                 "{\"status\":\"ok\",\"ready\":false,\"error\":\"\"}");
        set_source("/themes/ristretto/0-launch.mp4", OWE_KIND_VIDEO);
        CHECK(g_app.job == NULL && g_app.media_pending);
        {
            int sends_after_probe = skip_sends;
            owed_app_apply_policy();
            CHECK(skip_sends == sends_after_probe);
        }
        snprintf(supervisor_reply, sizeof(supervisor_reply),
                 "{\"status\":\"ok\",\"ready\":true,\"error\":\"\","
                 "\"path\":\"/themes/ristretto/0-launch.mp4\",\"kind\":\"video\","
                 "\"max_width\":1920,\"max_height\":1080}");
        check_media_ready();
        CHECK(g_app.render_max_w == 1920 && g_app.render_max_h == 1080 && !g_app.media_pending);
        CHECK(g_app.job != NULL && video_job_last_w == 1920 && video_job_last_h == 1080);

        /* Both pause and resume must reach the renderer while a job runs. */
        owed_policy_set_manual_pause(g_app.policy, true);
        owed_app_on_policy_changed();
        CHECK(renderer.paused);
        owed_policy_set_manual_pause(g_app.policy, false);
        owed_app_on_policy_changed();
        CHECK(!renderer.paused);
        cancel_job();

        /* Periodic render output refresh outside Hyprland catches monitor growth
         * after media_pending is false and re-evaluates against the larger size. */
        snprintf(supervisor_reply, sizeof(supervisor_reply),
                 "{\"status\":\"ok\",\"ready\":true,\"error\":\"\","
                 "\"path\":\"/themes/ristretto/0-launch.mp4\",\"kind\":\"video\","
                 "\"max_width\":3840,\"max_height\":2160}");
        refresh_render_output_size();
        CHECK(g_app.render_max_w == 3840 && g_app.render_max_h == 2160);
        CHECK(g_app.job != NULL && video_job_last_w == 3840 && video_job_last_h == 2160);
        cancel_job();

        /* Outside Hyprland, a failed video behind the shell's still must not
         * restart the renderer for a pre-load probe or keep polling (#79), and
         * a warm renderer whose load is rejected still stops on expiry (#87). */
        g_app.engine = OWE_ENGINE_SHELL;
        g_app.shell_enabled = 1;
        g_app.handoff_pending = false;
        g_app.media_pending = false;
        g_app.media_ready = false;
        g_app.loaded_path[0] = '\0';
        g_app.loaded_kind[0] = '\0';
        g_app.render_max_w = 0;
        g_app.render_max_h = 0;
        g_app.render_size_probed = false;
        g_app.renderer_warm_until_ms = 0;
        renderer.down = true;
        copy_path(g_app.source_path, sizeof(g_app.source_path), "/themes/ristretto/bad.mp4");
        snprintf(g_app.source_kind, sizeof(g_app.source_kind), "video");
        copy_path(g_app.fail_path, sizeof(g_app.fail_path), "/themes/ristretto/bad.mp4");
        {
            int starts_before = renderer.starts;
            int64_t now = monotonic_ms();
            owed_app_apply_policy();
            CHECK(renderer.starts == starts_before && !g_app.handoff_pending);
            CHECK(daemon_poll_timeout_ms(now, now, false, false) != 5);
        }
        g_app.fail_path[0] = '\0';
        g_app.render_max_w = 0;
        g_app.render_max_h = 0;
        renderer.down = false;
        renderer.fail_load = true;
        snprintf(supervisor_reply, sizeof(supervisor_reply),
                 "{\"status\":\"ok\",\"ready\":false,\"error\":\"\"}");
        {
            int stops_before = renderer.stops;
            g_app.renderer_warm_until_ms = monotonic_ms() - 1;
            set_source("/themes/ristretto/rejected.mp4", OWE_KIND_VIDEO);
            renderer.fail_load = false;
            CHECK(strcmp(g_app.fail_path, "/themes/ristretto/rejected.mp4") == 0);
            process_shell_handoff();
            CHECK(renderer.stops == stops_before + 1);
        }

        /* A downscaled cached video remains current for theme-set refreshes
         * while its original source file is unchanged, and reloads once the
         * source file is replaced (#84). */
        {
            char dir[] = "/tmp/owe-pr73-current-XXXXXX";
            char src[PATH_MAX], tmp[PATH_MAX];
            CHECK(mkdtemp(dir) != NULL);
            snprintf(src, sizeof(src), "%s/clip.mp4", dir);
            snprintf(tmp, sizeof(tmp), "%s/clip.mp4.new", dir);
            FILE *f = fopen(src, "wb");
            CHECK(f != NULL);
            fputs("orig", f);
            fclose(f);

            g_app.engine = OWE_ENGINE_RENDERER;
            g_app.shell_enabled = 0;
            g_app.handoff_pending = false;
            g_app.media_pending = false;
            g_app.media_ready = false;
            g_app.loop_still[0] = '\0';
            g_app.loop_path[0] = '\0';
            g_app.loaded_path[0] = '\0';
            g_app.loaded_kind[0] = '\0';
            g_app.render_max_w = 1920;
            g_app.render_max_h = 1080;
            renderer.down = false;
            snprintf(video_cache_ready_path, sizeof(video_cache_ready_path),
                     "/cache/video-18-1920x1080.mp4");
            video_cache_ready = true;
            owed_app_on_background_changed(src);
            CHECK(strcmp(g_app.loaded_path, "/cache/video-18-1920x1080.mp4") == 0);
            snprintf(supervisor_reply, sizeof(supervisor_reply),
                     "{\"status\":\"ok\",\"ready\":true,\"error\":\"\","
                     "\"path\":\"/cache/video-18-1920x1080.mp4\",\"kind\":\"video\"}");
            check_media_ready();
            CHECK(g_app.media_ready && owed_app_background_is_current(src));

            f = fopen(tmp, "wb");
            CHECK(f != NULL);
            fputs("replaced", f);
            fclose(f);
            CHECK(rename(tmp, src) == 0);
            CHECK(!owed_app_background_is_current(src));
            unlink(src);
            rmdir(dir);
            video_cache_ready = false;
        }
    }

    owed_policy_free(g_app.policy);
    puts("lock policy and still transition checks passed");
    return 0;
}
