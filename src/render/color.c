#include "color.h"

#include <stdlib.h>
#include <unistd.h>
#include <wayland-client.h>

#include "log.h"
#include "render.h"
#include "color-management-v1-client-protocol.h"

struct owe_color {
    struct wp_color_manager_v1 *manager;
    /* BT.2020 with the PQ curve. */
    struct wp_image_description_v1 *pq;
    bool pq_ready;
    bool parametric;
    bool has_pq;
    bool has_bt2020;
    bool has_perceptual;
};

struct owe_color_output {
    struct owe_color *color;
    struct wp_color_management_output_v1 *output;
    struct wp_color_management_surface_v1 *surface;
    /* What the screen shows, while the compositor describes it. */
    struct wp_image_description_v1 *description;
    struct wp_image_description_info_v1 *info;
    bool described_hdr;
    bool hdr;
    bool marked;
};

static void pq_failed(void *data, struct wp_image_description_v1 *description, uint32_t cause,
                      const char *msg) {
    (void)data;
    (void)description;
    OWE_WARN("compositor rejected the HDR image description: cause %u, %s", cause, msg);
}

static void pq_ready(void *data, struct wp_image_description_v1 *description, uint32_t identity) {
    struct owe_color *color = data;
    (void)description;
    (void)identity;
    color->pq_ready = true;
    owe_app_request_render();
}

static void ready2_unused(void *data, struct wp_image_description_v1 *description,
                          uint32_t identity_hi, uint32_t identity_lo) {
    (void)data;
    (void)description;
    (void)identity_hi;
    (void)identity_lo;
}

static const struct wp_image_description_v1_listener pq_listener = {
    .failed = pq_failed,
    .ready = pq_ready,
    .ready2 = ready2_unused,
};

static void supported_intent(void *data, struct wp_color_manager_v1 *manager, uint32_t intent) {
    struct owe_color *color = data;
    (void)manager;
    if (intent == WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL) color->has_perceptual = true;
}

static void supported_feature(void *data, struct wp_color_manager_v1 *manager, uint32_t feature) {
    struct owe_color *color = data;
    (void)manager;
    if (feature == WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC) color->parametric = true;
}

static void supported_tf_named(void *data, struct wp_color_manager_v1 *manager, uint32_t tf) {
    struct owe_color *color = data;
    (void)manager;
    if (tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ) color->has_pq = true;
}

static void supported_primaries_named(void *data, struct wp_color_manager_v1 *manager,
                                      uint32_t primaries) {
    struct owe_color *color = data;
    (void)manager;
    if (primaries == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020) color->has_bt2020 = true;
}

static void supported_done(void *data, struct wp_color_manager_v1 *manager) {
    struct owe_color *color = data;
    struct wp_image_description_creator_params_v1 *params;
    if (color->pq || !owe_color_supported(color)) return;
    params = wp_color_manager_v1_create_parametric_creator(manager);
    wp_image_description_creator_params_v1_set_tf_named(
        params, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
    wp_image_description_creator_params_v1_set_primaries_named(
        params, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    color->pq = wp_image_description_creator_params_v1_create(params);
    wp_image_description_v1_add_listener(color->pq, &pq_listener, color);
}

static const struct wp_color_manager_v1_listener manager_listener = {
    .supported_intent = supported_intent,
    .supported_feature = supported_feature,
    .supported_tf_named = supported_tf_named,
    .supported_primaries_named = supported_primaries_named,
    .done = supported_done,
};

struct owe_color *owe_color_new(struct wl_registry *registry, uint32_t name) {
    struct owe_color *color = calloc(1, sizeof(*color));
    if (!color) return NULL;
    color->manager = wl_registry_bind(registry, name, &wp_color_manager_v1_interface, 1);
    if (!color->manager) {
        free(color);
        return NULL;
    }
    wp_color_manager_v1_add_listener(color->manager, &manager_listener, color);
    return color;
}

void owe_color_free(struct owe_color *color) {
    if (!color) return;
    if (color->pq) wp_image_description_v1_destroy(color->pq);
    wp_color_manager_v1_destroy(color->manager);
    free(color);
}

bool owe_color_supported(const struct owe_color *color) {
    return color && color->parametric && color->has_pq && color->has_bt2020 &&
           color->has_perceptual;
}

static void info_done(void *data, struct wp_image_description_info_v1 *info) {
    struct owe_color_output *out = data;
    wp_image_description_info_v1_destroy(info);
    out->info = NULL;
    if (out->hdr == out->described_hdr) return;
    out->hdr = out->described_hdr;
    OWE_INFO("screen HDR %s", out->hdr ? "on" : "off");
    owe_app_request_render();
}

static void info_icc_file(void *data, struct wp_image_description_info_v1 *info, int32_t icc,
                          uint32_t size) {
    (void)data;
    (void)info;
    (void)size;
    close(icc);
}

static void info_tf_named(void *data, struct wp_image_description_info_v1 *info, uint32_t tf) {
    struct owe_color_output *out = data;
    (void)info;
    out->described_hdr = tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ ||
                         tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_HLG;
}

static void info_primaries(void *data, struct wp_image_description_info_v1 *info, int32_t r_x,
                           int32_t r_y, int32_t g_x, int32_t g_y, int32_t b_x, int32_t b_y,
                           int32_t w_x, int32_t w_y) {
    (void)data;
    (void)info;
    (void)r_x;
    (void)r_y;
    (void)g_x;
    (void)g_y;
    (void)b_x;
    (void)b_y;
    (void)w_x;
    (void)w_y;
}

static void info_value(void *data, struct wp_image_description_info_v1 *info, uint32_t value) {
    (void)data;
    (void)info;
    (void)value;
}

static void info_luminances(void *data, struct wp_image_description_info_v1 *info, uint32_t min_lum,
                            uint32_t max_lum, uint32_t reference_lum) {
    (void)data;
    (void)info;
    (void)min_lum;
    (void)max_lum;
    (void)reference_lum;
}

static void info_target_luminance(void *data, struct wp_image_description_info_v1 *info,
                                  uint32_t min_lum, uint32_t max_lum) {
    (void)data;
    (void)info;
    (void)min_lum;
    (void)max_lum;
}

static const struct wp_image_description_info_v1_listener info_listener = {
    .done = info_done,
    .icc_file = info_icc_file,
    .primaries = info_primaries,
    .primaries_named = info_value,
    .tf_power = info_value,
    .tf_named = info_tf_named,
    .luminances = info_luminances,
    .target_primaries = info_primaries,
    .target_luminance = info_target_luminance,
    .target_max_cll = info_value,
    .target_max_fall = info_value,
};

static void drop_description(struct owe_color_output *out) {
    if (out->info) wp_image_description_info_v1_destroy(out->info);
    if (out->description) wp_image_description_v1_destroy(out->description);
    out->info = NULL;
    out->description = NULL;
}

static void description_failed(void *data, struct wp_image_description_v1 *description,
                               uint32_t cause, const char *msg) {
    (void)data;
    (void)description;
    OWE_WARN("no color description for the screen: cause %u, %s", cause, msg);
}

static void description_ready(void *data, struct wp_image_description_v1 *description,
                              uint32_t identity) {
    struct owe_color_output *out = data;
    (void)identity;
    out->described_hdr = false;
    out->info = wp_image_description_v1_get_information(description);
    wp_image_description_info_v1_add_listener(out->info, &info_listener, out);
}

static const struct wp_image_description_v1_listener description_listener = {
    .failed = description_failed,
    .ready = description_ready,
    .ready2 = ready2_unused,
};

static void image_description_changed(void *data, struct wp_color_management_output_v1 *output) {
    struct owe_color_output *out = data;
    drop_description(out);
    out->description = wp_color_management_output_v1_get_image_description(output);
    wp_image_description_v1_add_listener(out->description, &description_listener, out);
}

static const struct wp_color_management_output_v1_listener output_listener = {
    .image_description_changed = image_description_changed,
};

struct owe_color_output *owe_color_output_new(struct owe_color *color, struct wl_output *output,
                                              struct wl_surface *surface) {
    struct owe_color_output *out;
    if (!color) return NULL;
    out = calloc(1, sizeof(*out));
    if (!out) return NULL;
    out->color = color;
    out->surface = wp_color_manager_v1_get_surface(color->manager, surface);
    out->output = wp_color_manager_v1_get_output(color->manager, output);
    wp_color_management_output_v1_add_listener(out->output, &output_listener, out);
    image_description_changed(out, out->output);
    return out;
}

void owe_color_output_free(struct owe_color_output *out) {
    if (!out) return;
    drop_description(out);
    wp_color_management_output_v1_destroy(out->output);
    wp_color_management_surface_v1_destroy(out->surface);
    free(out);
}

bool owe_color_output_hdr(const struct owe_color_output *out) {
    return out && out->hdr && out->color->pq_ready;
}

void owe_color_output_mark(struct owe_color_output *out, bool hdr) {
    if (!out || out->marked == hdr) return;
    if (hdr) {
        wp_color_management_surface_v1_set_image_description(
            out->surface, out->color->pq, WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
    } else {
        wp_color_management_surface_v1_unset_image_description(out->surface);
    }
    out->marked = hdr;
}
