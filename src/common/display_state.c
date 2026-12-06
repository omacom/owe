#include "display_state.h"
#include "yyjson.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DRM_CACHE_REVALIDATE_MS 2000

static int read_attr_fd(int fd, char *out, size_t size) {
    ssize_t n;
    if (fd < 0 || !out || size < 2) return -1;
    do {
        n = pread(fd, out, size - 1, 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) return -1;
    out[n] = '\0';
    out[strcspn(out, "\r\n")] = '\0';
    return 0;
}

static int open_attr(const char *root, const char *name, const char *key) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/%s/%s", root, name, key) >= (int)sizeof(path)) return -1;
    return open(path, O_RDONLY | O_CLOEXEC);
}

static int attribute(const char *root, const char *name, const char *key, char *out, size_t size) {
    int fd = open_attr(root, name, key);
    if (fd < 0) return -1;
    int rc = read_attr_fd(fd, out, size);
    close(fd);
    return rc;
}

static int parse_dpms(const char *dpms) {
    if (strcmp(dpms, "On") == 0) return 0;
    if (strcmp(dpms, "Off") == 0 || strcmp(dpms, "Standby") == 0 || strcmp(dpms, "Suspend") == 0) {
        return 1;
    }
    return -1;
}

bool owe_drm_dpms_enabled(void) {
    const char *value = getenv("OWE_DRM_DPMS");
    return !value || strcmp(value, "0") != 0;
}

int owe_drm_all_off(const char *root) {
    if (!owe_drm_dpms_enabled()) return -1;
    DIR *dir = opendir(root);
    if (!dir) return -1;
    struct dirent *entry;
    bool known = false, unknown = false;
    int result = -1;
    while ((entry = readdir(dir))) {
        if (!strchr(entry->d_name, '-')) continue;
        char status[64] = "", dpms[64] = "";
        if (attribute(root, entry->d_name, "status", status, sizeof(status)) < 0) continue;
        if (strcmp(status, "disconnected") == 0) continue;
        if (strcmp(status, "connected") != 0 ||
            attribute(root, entry->d_name, "dpms", dpms, sizeof(dpms)) < 0) {
            unknown = true;
            continue;
        }
        int state = parse_dpms(dpms);
        if (state == 0) { result = 0; goto done; }
        if (state < 0) unknown = true;
        else known = true;
    }
    if (known && !unknown) result = 1;
done:
    closedir(dir);
    return result;
}

/* Resolve the unique connected sysfs connector matching "-<name>" and read its
 * DPMS state. When conn is non-NULL, keep the open fds for fast pread checks. */
static int resolve_connector(const char *root, const char *name, owe_drm_connector_t *conn,
                             int64_t now_ms) {
    DIR *dir;
    struct dirent *entry;
    char suffix[300];
    size_t slen;
    int result = -1;
    int matched_status_fd = -1;
    int matched_dpms_fd = -1;
    bool matched = false;
    if (conn) owe_drm_connector_close(conn);
    if (!owe_drm_dpms_enabled()) return -1;
    if (!root || !name || !*name) return -1;
    if (snprintf(suffix, sizeof(suffix), "-%s", name) >= (int)sizeof(suffix)) return -1;
    slen = strlen(suffix);
    dir = opendir(root);
    if (!dir) return -1;
    while ((entry = readdir(dir))) {
        char status[64] = "";
        char dpms[64] = "";
        size_t len = strlen(entry->d_name);
        int status_fd;
        int dpms_fd;
        if (len < slen || strcmp(entry->d_name + len - slen, suffix) != 0) continue;
        status_fd = open_attr(root, entry->d_name, "status");
        if (status_fd < 0) continue;
        if (read_attr_fd(status_fd, status, sizeof(status)) < 0 ||
            strcmp(status, "connected") != 0) {
            close(status_fd);
            continue;
        }
        /* Connector names can repeat across GPUs. A name alone cannot select the GPU. */
        if (matched) {
            close(status_fd);
            if (matched_status_fd >= 0) close(matched_status_fd);
            if (matched_dpms_fd >= 0) close(matched_dpms_fd);
            matched_status_fd = -1;
            matched_dpms_fd = -1;
            result = -1;
            break;
        }
        matched = true;
        dpms_fd = open_attr(root, entry->d_name, "dpms");
        if (dpms_fd < 0) {
            close(status_fd);
            result = -1;
            continue;
        }
        if (read_attr_fd(dpms_fd, dpms, sizeof(dpms)) < 0) {
            close(status_fd);
            close(dpms_fd);
            result = -1;
            continue;
        }
        result = parse_dpms(dpms);
        if (conn) {
            matched_status_fd = status_fd;
            matched_dpms_fd = dpms_fd;
        } else {
            close(status_fd);
            close(dpms_fd);
        }
    }
    closedir(dir);
    if (conn) {
        if (matched_status_fd >= 0 && matched_dpms_fd >= 0) {
            conn->status_fd_plus1 = matched_status_fd + 1;
            conn->dpms_fd_plus1 = matched_dpms_fd + 1;
        } else {
            if (matched_status_fd >= 0) close(matched_status_fd);
            if (matched_dpms_fd >= 0) close(matched_dpms_fd);
        }
        conn->resolved_ms = now_ms ? now_ms : 1;
    }
    return result;
}

/* 1 when the named connector is off, 0 when it is on, -1 when unknown. */
int owe_drm_connector_state(const char *root, const char *name) {
    return resolve_connector(root, name, NULL, 0);
}

int owe_drm_connector_state_cached(const char *root, const char *name,
                                   owe_drm_connector_t *conn, int64_t now_ms) {
    if (!conn) return resolve_connector(root, name, NULL, 0);
    if (!owe_drm_dpms_enabled()) {
        owe_drm_connector_close(conn);
        return -1;
    }
    if (conn->resolved_ms && now_ms - conn->resolved_ms < DRM_CACHE_REVALIDATE_MS) {
        if (conn->status_fd_plus1 > 0 && conn->dpms_fd_plus1 > 0) {
            char status[64] = "";
            char dpms[64] = "";
            if (read_attr_fd(conn->status_fd_plus1 - 1, status, sizeof(status)) == 0 &&
                strcmp(status, "connected") == 0 &&
                read_attr_fd(conn->dpms_fd_plus1 - 1, dpms, sizeof(dpms)) == 0) {
                return parse_dpms(dpms);
            }
            /* Connector changed or vanished; re-scan immediately. */
            return resolve_connector(root, name, conn, now_ms);
        }
        /* No unique connector existed on the last scan; wait until revalidate. */
        return -1;
    }
    return resolve_connector(root, name, conn, now_ms);
}

static bool flag(yyjson_val *value) {
    return yyjson_is_bool(value) ? yyjson_get_bool(value) : yyjson_get_int(value) != 0;
}

static bool monitor_covered(yyjson_val *monitor, yyjson_val *clients, bool fullscreen_only) {
    size_t j, jmax;
    yyjson_val *client;
    yyjson_val *dpms;
    yyjson_val *active;
    yyjson_val *special;
    if (!yyjson_is_obj(monitor)) return false;
    if (flag(yyjson_obj_get(monitor, "disabled"))) return false;
    dpms = yyjson_obj_get(monitor, "dpmsStatus");
    if (dpms && !flag(dpms)) return false;
    active = yyjson_obj_get(yyjson_obj_get(monitor, "activeWorkspace"), "id");
    special = yyjson_obj_get(yyjson_obj_get(monitor, "specialWorkspace"), "id");
    if (!yyjson_is_int(active)) return false;
    yyjson_arr_foreach(clients, j, jmax, client) {
        yyjson_val *mapped;
        yyjson_val *workspace;
        int id;
        if (flag(yyjson_obj_get(client, "hidden"))) continue;
        mapped = yyjson_obj_get(client, "mapped");
        if (mapped && !flag(mapped)) continue;
        workspace = yyjson_obj_get(yyjson_obj_get(client, "workspace"), "id");
        if (!yyjson_is_int(workspace)) continue;
        id = yyjson_get_int(workspace);
        if (id != yyjson_get_int(active) &&
            (!special || !yyjson_get_int(special) || id != yyjson_get_int(special))) continue;
        if (fullscreen_only && yyjson_get_int(yyjson_obj_get(client, "fullscreen")) != 2) continue;
        return true;
    }
    return false;
}

bool owe_outputs_covered_docs(yyjson_doc *c, yyjson_doc *m, bool fullscreen_only) {
    yyjson_val *cr = c ? yyjson_doc_get_root(c) : NULL;
    yyjson_val *mr = m ? yyjson_doc_get_root(m) : NULL;
    bool covered = false;
    size_t i, imax;
    yyjson_val *monitor;
    if (!yyjson_is_arr(cr) || !yyjson_is_arr(mr)) return false;
    yyjson_arr_foreach(mr, i, imax, monitor) {
        if (flag(yyjson_obj_get(monitor, "disabled"))) continue;
        yyjson_val *dpms = yyjson_obj_get(monitor, "dpmsStatus");
        if (dpms && !flag(dpms)) continue;
        if (!monitor_covered(monitor, cr, fullscreen_only)) return false;
        covered = true;
    }
    return covered;
}

/* Comma separated names of monitors where a window covers the output. */
bool owe_outputs_covered_list(yyjson_doc *c, yyjson_doc *m, bool fullscreen_only, char *out,
                              size_t out_len) {
    yyjson_val *cr = c ? yyjson_doc_get_root(c) : NULL;
    yyjson_val *mr = m ? yyjson_doc_get_root(m) : NULL;
    size_t i, imax;
    yyjson_val *monitor;
    size_t used = 0;
    if (!out || out_len < 2) return false;
    out[0] = '\0';
    if (!yyjson_is_arr(cr) || !yyjson_is_arr(mr)) return false;
    yyjson_arr_foreach(mr, i, imax, monitor) {
        yyjson_val *name;
        if (flag(yyjson_obj_get(monitor, "disabled"))) continue;
        yyjson_val *dpms = yyjson_obj_get(monitor, "dpmsStatus");
        if (dpms && !flag(dpms)) continue;
        if (!monitor_covered(monitor, cr, fullscreen_only)) continue;
        name = yyjson_obj_get(monitor, "name");
        if (!yyjson_is_str(name)) continue;
        used += (size_t)snprintf(out + used, out_len - used, "%s%s",
                                 used ? "," : "", yyjson_get_str(name));
        if (used >= out_len) {
            out[out_len - 1] = '\0';
            return true;
        }
    }
    return out[0] != '\0';
}

bool owe_outputs_covered(const char *clients, const char *monitors, bool fullscreen_only) {
    yyjson_doc *c = clients ? yyjson_read(clients, strlen(clients), 0) : NULL;
    yyjson_doc *m = monitors ? yyjson_read(monitors, strlen(monitors), 0) : NULL;
    bool covered = owe_outputs_covered_docs(c, m, fullscreen_only);
    yyjson_doc_free(c);
    yyjson_doc_free(m);
    return covered;
}
