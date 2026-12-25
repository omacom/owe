#pragma once

#include <stdbool.h>
#include <stdint.h>

struct wl_output;
struct wl_registry;
struct wl_surface;
struct owe_color;
struct owe_color_output;

/* HDR through wp_color_management. The compositor converts an HDR surface for
 * each screen, so a surface that spans screens needs no care here. */
struct owe_color *owe_color_new(struct wl_registry *registry, uint32_t name);
void owe_color_free(struct owe_color *color);

/* The compositor takes surfaces in BT.2020 with the PQ curve. */
bool owe_color_supported(const struct owe_color *color);

/* The brightest HDR screen in cd/m2, which HDR video has to fit, or 0 when unknown. */
uint32_t owe_color_peak(const struct owe_color *color);

/* The color state of one screen and its surface. NULL without a manager. */
struct owe_color_output *owe_color_output_new(struct owe_color *color, struct wl_output *output,
                                              struct wl_surface *surface);
void owe_color_output_free(struct owe_color_output *output);

/* The screen is in HDR mode and its surface can be marked as HDR. */
bool owe_color_output_hdr(const struct owe_color_output *output);

/* Mark the next commit of the surface as BT.2020 PQ, or as plain sRGB. */
void owe_color_output_mark(struct owe_color_output *output, bool hdr);
