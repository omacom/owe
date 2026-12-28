#pragma once

#include <stdbool.h>
#include <stdint.h>

struct owe_mpv;
struct owe_wayland;
struct owe_output;

struct owe_mpv *owe_mpv_new(struct owe_wayland *wl);
void owe_mpv_free(struct owe_mpv *m);

int owe_mpv_load(struct owe_mpv *m, const char *path, bool loop);
void owe_mpv_stop(struct owe_mpv *m);
void owe_mpv_set_paused(struct owe_mpv *m, bool paused);
void owe_mpv_set_muted(struct owe_mpv *m, bool muted);
/* A loop paused for a few seconds releases its decoder. */
int owe_mpv_release_wait(struct owe_mpv *m);
bool owe_mpv_decoder_held(struct owe_mpv *m);
void owe_mpv_restore_decoder(struct owe_mpv *m);
int owe_mpv_await_frame(struct owe_mpv *m);
/* Counts the frames to draw, so an output can tell whether it shows the last. */
uint64_t owe_mpv_frame_serial(struct owe_mpv *m);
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
