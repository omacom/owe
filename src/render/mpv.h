#pragma once

#include <stdbool.h>

struct owe_mpv;
struct owe_wayland;
struct owe_output;

struct owe_mpv *owe_mpv_new(struct owe_wayland *wl);
void owe_mpv_free(struct owe_mpv *m);

int owe_mpv_load(struct owe_mpv *m, const char *path, const char *panorama, bool loop);
void owe_mpv_outputs_changed(struct owe_mpv *m);
struct owe_mpv *owe_mpv_secondary(struct owe_mpv *m);
struct owe_mpv *owe_mpv_for_output(struct owe_mpv *m, const struct owe_output *out);
bool owe_mpv_is_panorama(struct owe_mpv *m);
void owe_mpv_request_frames(struct owe_mpv *m);
void owe_mpv_stop(struct owe_mpv *m);
void owe_mpv_set_paused(struct owe_mpv *m, bool paused);
void owe_mpv_set_muted(struct owe_mpv *m, bool muted);
bool owe_mpv_eof(struct owe_mpv *m);

bool owe_mpv_has_video(struct owe_mpv *m);
bool owe_mpv_is_paused(struct owe_mpv *m);
bool owe_mpv_ready(struct owe_mpv *m);
bool owe_mpv_has_frame(struct owe_mpv *m);
const char *owe_mpv_path(struct owe_mpv *m);
int owe_mpv_video_size(struct owe_mpv *m, int *w, int *h);

int owe_mpv_fd(struct owe_mpv *m);
bool owe_mpv_process_updates(struct owe_mpv *m);
void owe_mpv_render_output(struct owe_mpv *m, struct owe_output *out);
int owe_mpv_render_fbo(struct owe_mpv *m, int fbo, int w, int h);
int owe_mpv_prepare_frame(struct owe_mpv *m, int w, int h);
int owe_mpv_snapshot(struct owe_mpv *m, const char *path, int w, int h);
void owe_mpv_report_swap(struct owe_mpv *m);
double owe_mpv_time_pos(struct owe_mpv *m);
/* How many copies of the file the current loop plays as; 1 for a file on its own. */
int owe_mpv_loop_copies(struct owe_mpv *m);
const char *owe_mpv_error(struct owe_mpv *m);
const char *owe_mpv_hwdec(struct owe_mpv *m);
