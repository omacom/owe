#include "hypr.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "common_ipc.h"
#include "daemon.h"
#include "display_state.h"
#include "log.h"
#include "yyjson.h"

struct owed_hypr {
    char sock_dir[PATH_MAX];
    int event_fd;
    char event_buf[65536];
    size_t event_len;
    yyjson_doc *clients_doc;
    yyjson_doc *monitors_doc;
    bool layers_dirty;
    int drm_off;
    bool any_fullscreen;
    bool any_window_visible;
    bool all_monitors_off;
    bool locked;
    bool screensaver;
    bool animations_off;
    bool shell_background_opened;
    int monitor_count;
    int max_output_w;
    int max_output_h;
    char covered[1024];
};

/* The session environment keeps the Hyprland signature from login. A
 * compositor restart starts a new instance with a new signature, so fall
 * back to the newest runtime instance that has an event socket. */
static void resolve_sock_dir(struct owed_hypr *h) {
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    const char *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
    char root[PATH_MAX];
    char best[PATH_MAX] = "";
    time_t best_mtime = 0;
    DIR *dir;
    struct dirent *entry;

    h->sock_dir[0] = '\0';
    if (!runtime || !*runtime) {
        return;
    }
    if (sig && *sig) {
        char candidate[PATH_MAX];
        char sock[PATH_MAX + 32];
        if (snprintf(candidate, sizeof(candidate), "%s/hypr/%s", runtime, sig) <
                (int)sizeof(candidate) &&
            snprintf(sock, sizeof(sock), "%s/.socket2.sock", candidate) < (int)sizeof(sock) &&
            access(sock, F_OK) == 0) {
            snprintf(h->sock_dir, sizeof(h->sock_dir), "%s", candidate);
            return;
        }
    }
    if (snprintf(root, sizeof(root), "%s/hypr", runtime) >= (int)sizeof(root)) {
        return;
    }
    dir = opendir(root);
    if (!dir) {
        return;
    }
    while ((entry = readdir(dir))) {
        char candidate[PATH_MAX];
        char sock[PATH_MAX + 32];
        struct stat st;
        if (entry->d_name[0] == '.') {
            continue;
        }
        if (snprintf(candidate, sizeof(candidate), "%s/%s", root, entry->d_name) >=
            (int)sizeof(candidate)) {
            continue;
        }
        if (stat(candidate, &st) != 0 || !S_ISDIR(st.st_mode)) {
            continue;
        }
        if (snprintf(sock, sizeof(sock), "%s/.socket2.sock", candidate) >= (int)sizeof(sock)) {
            continue;
        }
        if (access(sock, F_OK) != 0) {
            continue;
        }
        if (!best[0] || st.st_mtime > best_mtime) {
            snprintf(best, sizeof(best), "%s", candidate);
            best_mtime = st.st_mtime;
        }
    }
    closedir(dir);
    if (best[0]) {
        snprintf(h->sock_dir, sizeof(h->sock_dir), "%s", best);
    }
}

static int connect_socket(struct owed_hypr *h, const char *name) {
    char path[PATH_MAX + 32];
    if (!h->sock_dir[0]) return -1;
    snprintf(path, sizeof(path), "%s/%s", h->sock_dir, name);
    int fd = owe_ipc_connect(path);
    if (fd >= 0) owe_ipc_set_timeout(fd, 250);
    return fd;
}

static void reconnect(struct owed_hypr *h) {
    if (h->event_fd >= 0) return;
    resolve_sock_dir(h);
    h->event_fd = connect_socket(h, ".socket2.sock");
    if (h->event_fd >= 0) {
        fcntl(h->event_fd, F_SETFL, O_NONBLOCK);
        OWE_INFO("hyprland connected at %s", h->sock_dir);
    }
}

static int request_doc(struct owed_hypr *h, const char *cmd, yyjson_doc **out, bool object) {
    int fd = connect_socket(h, ".socket.sock");
    if (fd < 0) return -1;
    char req[64];
    int bytes = snprintf(req, sizeof(req), "j/%s", cmd);
    char *buf = NULL;
    size_t used = 0;
    bool eof = false;
    if (send(fd, req, (size_t)bytes, MSG_NOSIGNAL) != bytes) goto done;
    for (;;) {
        char tmp[16384];
        ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
        if (n == 0) { eof = true; break; }
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (used + (size_t)n > 4 * 1024 * 1024) break;
        char *next = realloc(buf, used + (size_t)n + 1);
        if (!next) break;
        buf = next;
        memcpy(buf + used, tmp, (size_t)n);
        used += (size_t)n;
        buf[used] = '\0';
    }
done:
    close(fd);
    yyjson_doc *doc = eof && buf ? yyjson_read(buf, used, 0) : NULL;
    free(buf);
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    bool valid = object ? yyjson_is_obj(root) : yyjson_is_arr(root);
    if (!valid) { yyjson_doc_free(doc); return -1; }
    yyjson_doc_free(*out);
    *out = doc;
    return 0;
}

#define SCREENSAVER_NAMESPACE "org.omarchy.screensaver"

static bool level_has_screensaver(yyjson_val *layers) {
    size_t i, n;
    yyjson_val *layer;
    if (!yyjson_is_arr(layers)) return false;
    yyjson_arr_foreach(layers, i, n, layer) {
        yyjson_val *ns = yyjson_obj_get(layer, "namespace");
        if (yyjson_is_str(ns) && strcmp(yyjson_get_str(ns), SCREENSAVER_NAMESPACE) == 0) {
            return true;
        }
    }
    return false;
}

static bool layers_has_screensaver(yyjson_doc *doc) {
    yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
    size_t i, n, li, ln;
    yyjson_val *mon_key, *mon, *lvl_key, *lvl;
    if (!yyjson_is_obj(root)) return false;
    yyjson_obj_foreach(root, i, n, mon_key, mon) {
        yyjson_val *levels = yyjson_obj_get(mon, "levels");
        (void)mon_key;
        if (!yyjson_is_obj(levels)) continue;
        yyjson_obj_foreach(levels, li, ln, lvl_key, lvl) {
            (void)lvl_key;
            if (level_has_screensaver(lvl)) return true;
        }
    }
    return false;
}

static void recompute(struct owed_hypr *h, bool check_drm) {
    bool fs = h->any_fullscreen, vis = h->any_window_visible, off = h->all_monitors_off;
    bool locked = h->locked, screensaver = h->screensaver;
    int old_w = h->max_output_w, old_h = h->max_output_h;
    h->any_fullscreen = owe_outputs_covered_docs(h->clients_doc, h->monitors_doc, true);
    h->any_window_visible = owe_outputs_covered_docs(h->clients_doc, h->monitors_doc, false);
    owe_outputs_covered_list(h->clients_doc, h->monitors_doc, true, h->covered, sizeof(h->covered));
    /* Keep a failed layer query pending for the next monitor refresh. */
    if (h->layers_dirty) {
        yyjson_doc *layers = NULL;
        if (request_doc(h, "layers", &layers, true) == 0) {
            h->screensaver = layers_has_screensaver(layers);
            h->layers_dirty = false;
            yyjson_doc_free(layers);
        }
    }
    h->locked = false;
    if (h->monitors_doc) {
        yyjson_val *root = yyjson_doc_get_root(h->monitors_doc), *m;
        size_t i, n;
        int lit = 0;
        int max_w = 0, max_h = 0;
        h->monitor_count = (int)yyjson_arr_size(root);
        yyjson_arr_foreach(root, i, n, m) {
            yyjson_val *dpms = yyjson_obj_get(m, "dpmsStatus");
            yyjson_val *blockers = yyjson_obj_get(m, "solitaryBlockedBy");
            bool disabled = yyjson_get_bool(yyjson_obj_get(m, "disabled"));
            bool powered = !dpms || (yyjson_is_bool(dpms) ? yyjson_get_bool(dpms) : yyjson_get_int(dpms) != 0);
            if (!disabled) {
                int mw = (int)yyjson_get_int(yyjson_obj_get(m, "width"));
                int mh = (int)yyjson_get_int(yyjson_obj_get(m, "height"));
                int transform = (int)yyjson_get_int(yyjson_obj_get(m, "transform"));
                if (transform & 1) {
                    int tmp = mw;
                    mw = mh;
                    mh = tmp;
                }
                if (mw > max_w) max_w = mw;
                if (mh > max_h) max_h = mh;
                if (powered) lit++;
            }
            /* A held ext-session-lock is one reason a monitor cannot go
             * solitary. Omarchy's lock never tells logind, so this is the
             * lock state OWE can see. */
            if (yyjson_is_arr(blockers)) {
                size_t bi, bn;
                yyjson_val *b;
                yyjson_arr_foreach(blockers, bi, bn, b) {
                    if (yyjson_is_str(b) && strcmp(yyjson_get_str(b), "LOCK") == 0) {
                        h->locked = true;
                    }
                }
            }
        }
        h->max_output_w = max_w;
        h->max_output_h = max_h;
        h->all_monitors_off = h->monitor_count > 0 && lit == 0;
    }
    if (check_drm) h->drm_off = owe_drm_all_off("/sys/class/drm");
    if (h->drm_off >= 0) h->all_monitors_off = h->drm_off != 0;
    if (fs != h->any_fullscreen || vis != h->any_window_visible || off != h->all_monitors_off ||
        locked != h->locked || screensaver != h->screensaver ||
        old_w != h->max_output_w || old_h != h->max_output_h)
        owed_app_on_policy_changed();
}

void owed_hypr_refresh_clients(struct owed_hypr *h) {
    if (h && request_doc(h, "clients", &h->clients_doc, false) == 0) recompute(h, false);
}

void owed_hypr_refresh_monitors(struct owed_hypr *h) {
    if (h && request_doc(h, "monitors", &h->monitors_doc, false) == 0) recompute(h, true);
}

/* Omarchy turns animations off, by its toggle or on a session that renders
 * on the CPU, through Hyprland's own option. */
static void refresh_animations(struct owed_hypr *h) {
    yyjson_doc *doc = NULL;
    if (request_doc(h, "getoption animations:enabled", &doc, true) != 0) return;
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *b = yyjson_obj_get(root, "bool"), *i = yyjson_obj_get(root, "int");
    bool off = yyjson_is_bool(b) ? !yyjson_get_bool(b) : yyjson_is_int(i) && yyjson_get_int(i) == 0;
    yyjson_doc_free(doc);
    h->animations_off = off;
}

void owed_hypr_refresh(struct owed_hypr *h) {
    if (!h) return;
    request_doc(h, "clients", &h->clients_doc, false);
    request_doc(h, "monitors", &h->monitors_doc, false);
    h->layers_dirty = true;
    refresh_animations(h);
    recompute(h, true);
}

void owed_hypr_tick(struct owed_hypr *h) {
    if (!h) return;
    bool disconnected = h->event_fd < 0;
    reconnect(h);
    if (disconnected && h->event_fd >= 0) owed_hypr_refresh(h);
    else owed_hypr_refresh_monitors(h);
}

struct owed_hypr *owed_hypr_new(void) {
    struct owed_hypr *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    h->event_fd = -1;
    h->drm_off = -1;
    reconnect(h);
    if (h->event_fd >= 0) {
        owed_hypr_refresh(h);
    }
    return h;
}

void owed_hypr_free(struct owed_hypr *h) {
    if (!h) return;
    if (h->event_fd >= 0) close(h->event_fd);
    yyjson_doc_free(h->clients_doc);
    yyjson_doc_free(h->monitors_doc);
    free(h);
}

int owed_hypr_event_fd(struct owed_hypr *h) { return h ? h->event_fd : -1; }

static bool event_is(const char *event, const char *name) {
    size_t len = strlen(name);
    return strncmp(event, name, len) == 0 && event[len] == '>' && event[len + 1] == '>';
}

int owed_hypr_poll(struct owed_hypr *h) {
    if (!h || h->event_fd < 0) return 0;
    ssize_t n = recv(h->event_fd, h->event_buf + h->event_len, sizeof(h->event_buf) - h->event_len - 1, 0);
    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
        close(h->event_fd);
        h->event_fd = -1;
        h->event_len = 0;
        return -1;
    }
    h->event_len += (size_t)n;
    h->event_buf[h->event_len] = '\0';
    size_t consumed = 0;
    bool need_clients = false;
    bool need_monitors = false;
    bool need_layers = false;
    bool need_animations = false;
    char *nl;
    while ((nl = memchr(h->event_buf + consumed, '\n', h->event_len - consumed))) {
        *nl = '\0';
        char *event = h->event_buf + consumed;
        if (strcmp(event, "openlayer>>omarchy-background") == 0) {
            h->shell_background_opened = true;
        } else if (event_is(event, "configreloaded")) {
            need_animations = true;
            need_monitors = true;
        } else if (event_is(event, "fullscreen") || event_is(event, "openwindow") ||
                   event_is(event, "closewindow") || event_is(event, "movewindow") ||
                   event_is(event, "movewindowv2") || event_is(event, "changefloatingmode") ||
                   event_is(event, "minimized") || event_is(event, "pin") ||
                   event_is(event, "changegroupactive") || event_is(event, "togglegroup") ||
                   event_is(event, "moveintogroup") || event_is(event, "moveoutofgroup")) {
            need_clients = true;
        } else if (event_is(event, "workspace") || event_is(event, "workspacev2") ||
                   event_is(event, "activespecial") || event_is(event, "activespecialv2") ||
                   event_is(event, "moveworkspace") || event_is(event, "moveworkspacev2") ||
                   event_is(event, "destroyworkspace") || event_is(event, "destroyworkspacev2") ||
                   event_is(event, "monitoradded") || event_is(event, "monitoraddedv2") ||
                   event_is(event, "monitorremoved") || event_is(event, "monitorremovedv2")) {
            need_monitors = true;
        } else if (strcmp(event, "openlayer>>" SCREENSAVER_NAMESPACE) == 0 ||
                   strcmp(event, "closelayer>>" SCREENSAVER_NAMESPACE) == 0) {
            need_layers = true;
        }
        consumed = (size_t)(nl - h->event_buf) + 1;
    }
    memmove(h->event_buf, h->event_buf + consumed, h->event_len - consumed);
    h->event_len -= consumed;
    if (h->event_len == sizeof(h->event_buf) - 1) h->event_len = 0;
    if (need_animations) refresh_animations(h);
    if (need_clients) request_doc(h, "clients", &h->clients_doc, false);
    if (need_monitors) request_doc(h, "monitors", &h->monitors_doc, false);
    if (need_layers) h->layers_dirty = true;
    if (need_clients || need_monitors || need_layers) recompute(h, need_monitors);
    return (need_clients || need_monitors || need_layers) ? 1 : 0;
}

bool owed_hypr_take_shell_background_opened(struct owed_hypr *h) {
    if (!h) return false;
    bool opened = h->shell_background_opened;
    h->shell_background_opened = false;
    return opened;
}

bool owed_hypr_any_fullscreen(struct owed_hypr *h) { return h && h->any_fullscreen; }
bool owed_hypr_any_window_visible(struct owed_hypr *h) { return h && h->any_window_visible; }
bool owed_hypr_all_monitors_off(struct owed_hypr *h) { return h && h->all_monitors_off; }
bool owed_hypr_locked(struct owed_hypr *h) { return h && h->locked; }
bool owed_hypr_screensaver(struct owed_hypr *h) { return h && h->screensaver; }
bool owed_hypr_animations_off(struct owed_hypr *h) { return h && h->animations_off; }
int owed_hypr_monitor_count(struct owed_hypr *h) { return h ? h->monitor_count : 0; }
void owed_hypr_max_output_size(struct owed_hypr *h, int *w, int *h_out) {
    if (w) *w = h ? h->max_output_w : 0;
    if (h_out) *h_out = h ? h->max_output_h : 0;
}
const char *owed_hypr_covered_names(struct owed_hypr *h) { return h ? h->covered : ""; }
