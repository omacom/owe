#include "color.h"

#include <stdlib.h>
#include <unistd.h>
#include <wayland-client.h>

#include "log.h"
#include "render.h"
#include "color-management-v1-client-protocol.h"

/* The PQ range in cd/m2, with the black in steps of 0.0001 as the protocol has it. */
#define PQ_MIN 50
#define PQ_WHITE 203
#define PQ_MAX 10000

struct owe_color {
    struct wp_color_manager_v1 *manager;
    struct owe_color_output *outputs;
    /* BT.2020 with the PQ curve, up to the peak in cd/m2, or 0 for all of PQ. */
    struct wp_image_description_v1 *pq;
    uint32_t peak;
    /* Replaces pq once the compositor accepts it. */
    struct wp_image_description_v1 *next_pq;
    uint32_t next_peak;
    bool parametric;
    bool has_luminances;
    bool has_mastering;
    bool has_pq;
    bool has_bt2020;
    bool has_perceptual;
};

struct owe_color_output {
    struct owe_color_output *next;
    struct owe_color *color;
    struct wp_color_management_output_v1 *output;
    struct wp_color_management_surface_v1 *surface;
    /* What the screen shows, while the compositor describes it. */
    struct wp_image_description_v1 *description;
    struct wp_image_description_info_v1 *info;
    bool described_hdr;
    uint32_t described_peak;
    bool hdr;
    uint32_t peak;
    bool marked;
};

static void pq_failed(void *data, struct wp_image_description_v1 *description, uint32_t cause,
                      const char *msg) {
    struct owe_color *color = data;
    wp_image_description_v1_destroy(description);
    color->next_pq = NULL;
    OWE_WARN("compositor rejected the HDR image description: cause %u, %s", cause, msg);
}

static void pq_ready(void *data, struct wp_image_description_v1 *description, uint32_t identity) {
    struct owe_color *color = data;
    (void)identity;
    if (color->pq) wp_image_description_v1_destroy(color->pq);
    color->pq = description;
    color->peak = color->next_peak;
    color->next_pq = NULL;
    /* The next commit marks the surfaces with the new description. */
    for (struct owe_color_output *out = color->outputs; out; out = out->next) {
        owe_color_output_mark(out, false);
    }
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

/* Describe HDR video up to the brightest HDR screen. Without the peak, some
 * compositors take it as 10000 cd/m2 and darken all of it to fit the screen. */
static void describe_pq(struct owe_color *color) {
    struct wp_image_description_creator_params_v1 *params;
    bool hdr = false;
    bool unknown = false;
    uint32_t peak = 0;
    for (struct owe_color_output *out = color->outputs; out; out = out->next) {
        if (!out->hdr) continue;
        hdr = true;
        unknown |= out->peak == 0;
        if (out->peak > peak) peak = out->peak;
    }
    if (!hdr || !owe_color_supported(color)) return;
    if (unknown) peak = 0;
    if (color->next_pq ? color->next_peak == peak : color->pq && color->peak == peak) return;
    if (color->next_pq) wp_image_description_v1_destroy(color->next_pq);
    params = wp_color_manager_v1_create_parametric_creator(color->manager);
    wp_image_description_creator_params_v1_set_tf_named(
        params, WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
    wp_image_description_creator_params_v1_set_primaries_named(
        params, WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);
    if (peak && color->has_luminances) {
        wp_image_description_creator_params_v1_set_luminances(params, PQ_MIN, peak, PQ_WHITE);
    }
    if (peak && color->has_mastering) {
        wp_image_description_creator_params_v1_set_mastering_luminance(params, PQ_MIN, peak);
    }
    color->next_peak = peak;
    color->next_pq = wp_image_description_creator_params_v1_create(params);
    wp_image_description_v1_add_listener(color->next_pq, &pq_listener, color);
}

static void supported_intent(void *data, struct wp_color_manager_v1 *manager, uint32_t intent) {
    struct owe_color *color = data;
    (void)manager;
    if (intent == WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL) color->has_perceptual = true;
}

static void supported_feature(void *data, struct wp_color_manager_v1 *manager, uint32_t feature) {
    struct owe_color *color = data;
    (void)manager;
    if (feature == WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC) color->parametric = true;
    if (feature == WP_COLOR_MANAGER_V1_FEATURE_SET_LUMINANCES) color->has_luminances = true;
    if (feature == WP_COLOR_MANAGER_V1_FEATURE_SET_MASTERING_DISPLAY_PRIMARIES) {
        color->has_mastering = true;
    }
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
    (void)manager;
    describe_pq(data);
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
    if (color->next_pq) wp_image_description_v1_destroy(color->next_pq);
    wp_color_manager_v1_destroy(color->manager);
    free(color);
}

bool owe_color_supported(const struct owe_color *color) {
    return color && color->parametric && color->has_pq && color->has_bt2020 &&
           color->has_perceptual;
}

uint32_t owe_color_peak(const struct owe_color *color) {
    return color ? color->peak : 0;
}

static void info_done(void *data, struct wp_image_description_info_v1 *info) {
    struct owe_color_output *out = data;
    wp_image_description_info_v1_destroy(info);
    out->info = NULL;
    if (out->hdr == out->described_hdr && out->peak == out->described_peak) return;
    out->hdr = out->described_hdr;
    out->peak = out->described_peak;
    OWE_INFO("screen HDR %s, peak %u cd/m2", out->hdr ? "on" : "off", out->peak);
    describe_pq(out->color);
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
    struct owe_color_output *out = data;
    (void)info;
    (void)min_lum;
    /* A peak below white or at the end of PQ is a default, not the screen. */
    out->described_peak = max_lum > PQ_WHITE && max_lum < PQ_MAX ? max_lum : 0;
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
    out->described_peak = 0;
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
    out->next = color->outputs;
    color->outputs = out;
    image_description_changed(out, out->output);
    return out;
}

void owe_color_output_free(struct owe_color_output *out) {
    if (!out) return;
    for (struct owe_color_output **link = &out->color->outputs; *link; link = &(*link)->next) {
        if (*link != out) continue;
        *link = out->next;
        break;
    }
    describe_pq(out->color);
    drop_description(out);
    wp_color_management_output_v1_destroy(out->output);
    wp_color_management_surface_v1_destroy(out->surface);
    free(out);
}

bool owe_color_output_hdr(const struct owe_color_output *out) {
    return out && out->hdr && out->color->pq;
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
