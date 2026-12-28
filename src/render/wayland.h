#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "display_state.h"

struct owe_wayland;
struct owe_egl;
struct owe_output;

typedef struct owe_output {
    struct owe_wayland *owner;
    uint32_t registry_name;
    struct wl_callback *frame_callback;
    struct wl_output *wl_output;
    char name[128];
    int32_t width;
    int32_t height;
    int32_t scale;
    int32_t preferred_scale;
    int32_t buffer_w;
    int32_t buffer_h;
    int configured;
    int frame_pending;
    int frame_ready;
    int skip_render;
    int drm_off;
    /* The last draw was a frame of a running fade, so the next frame
     * callback draws again. */
    int fading;
    /* The opaque region of the surface, and the size that it covers. */
    int opaque;
    int32_t opaque_w;
    int32_t opaque_h;
    int64_t drm_checked_ms;
    owe_drm_connector_t drm_conn;
    uint64_t swaps;
    uint64_t intro_swaps; /* since the renderer was last given an intro */
    uint64_t swap_failures;
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *layer;
    struct wl_egl_window *egl_window;
    struct wp_viewport *viewport;
    struct wp_fractional_scale_v1 *fractional;
    void *egl_surface;
    /* The surface takes HDR video: 10 bits per color in BT.2020 PQ. */
    bool hdr;
    struct owe_color_output *color;
    int egl_w;
    int egl_h;
    int swap_interval_set;
    struct owe_output *next;
} owe_output_t;

struct owe_wayland *owe_wayland_new(void);
void owe_wayland_free(struct owe_wayland *wl);
void owe_wayland_destroy_outputs(struct owe_wayland *wl);
void owe_wayland_set_egl(struct owe_wayland *wl, struct owe_egl *egl);
void owe_wayland_attach_egl(struct owe_wayland *wl, struct owe_egl *egl);

struct wl_display *owe_wayland_display(struct owe_wayland *wl);
int owe_wayland_fd(struct owe_wayland *wl);
int owe_wayland_dispatch(struct owe_wayland *wl);
int owe_wayland_dispatch_pending(struct owe_wayland *wl);
int owe_wayland_prepare_read(struct owe_wayland *wl, bool *want_write);
void owe_wayland_cancel_read(struct owe_wayland *wl);
int owe_wayland_finish_read(struct owe_wayland *wl, bool readable, bool writable);
void owe_wayland_flush(struct owe_wayland *wl);

void owe_wayland_request_render(void *opaque);
void owe_wayland_render_pending(struct owe_wayland *wl);
bool owe_wayland_has_pending_retry(struct owe_wayland *wl);
void owe_wayland_set_skipped(struct owe_wayland *wl, const char *names);
void owe_wayland_skipped_list(struct owe_wayland *wl, char *out, size_t out_len);

owe_output_t *owe_wayland_outputs(struct owe_wayland *wl);
int owe_wayland_output_count(struct owe_wayland *wl);

/* The compositor can take HDR surfaces, whatever the screens show now. */
bool owe_wayland_hdr_supported(struct owe_wayland *wl);
void owe_wayland_mark_intro(struct owe_wayland *wl);

void owe_output_buffer_size(const owe_output_t *out, int *w, int *h);
void owe_wayland_outputs_max_size(struct owe_wayland *wl, int *w, int *h);
