#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <unistd.h>

struct yyjson_doc;

/* Cached sysfs fds for one DRM connector. Zero-initialized state is closed
 * (descriptors are stored as fd + 1). */
typedef struct owe_drm_connector {
    int status_fd_plus1;
    int dpms_fd_plus1;
    int64_t resolved_ms;
} owe_drm_connector_t;

static inline void owe_drm_connector_close(owe_drm_connector_t *conn) {
    if (!conn) return;
    if (conn->status_fd_plus1 > 0) {
        close(conn->status_fd_plus1 - 1);
        conn->status_fd_plus1 = 0;
    }
    if (conn->dpms_fd_plus1 > 0) {
        close(conn->dpms_fd_plus1 - 1);
        conn->dpms_fd_plus1 = 0;
    }
    conn->resolved_ms = 0;
}

bool owe_drm_dpms_enabled(void);
/* Return -1 when connector data cannot establish the power state. */
int owe_drm_all_off(const char *root);
int owe_drm_connector_state(const char *root, const char *name);
int owe_drm_connector_state_cached(const char *root, const char *name,
                                   owe_drm_connector_t *conn, int64_t now_ms);
bool owe_outputs_covered(const char *clients, const char *monitors, bool fullscreen_only);
bool owe_outputs_covered_docs(struct yyjson_doc *clients, struct yyjson_doc *monitors,
                              bool fullscreen_only);
bool owe_outputs_covered_list(struct yyjson_doc *clients, struct yyjson_doc *monitors,
                              bool fullscreen_only, char *out, size_t out_len);
