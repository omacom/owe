#include "still.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>

#include "egl.h"
#include "log.h"
#include "render.h"
#include "wayland.h"

struct still_job {
    pthread_t thread;
    int done_fd[2];
    char path[4096];
    int max_w;
    int max_h;
    uint8_t *rgba;
    int w;
    int h;
    bool opaque;
    int rc;
    int ready;
    atomic_bool cancelled;
};

struct owe_still {
    struct owe_wayland *wl;
    struct owe_egl *egl;
    unsigned int tex;
    int tex_w;
    int tex_h;
    /* The image has no transparent pixel. */
    bool opaque;
    int max_w;
    int max_h;
    char path[4096];
    int fade_ms;
    bool fade_out;
    bool fade_in;
    bool fade_started;
    /* The still stays opaque over the video and its fade does not start. */
    bool held;
    struct timespec requested_at;
    struct timespec loaded_at;
    struct still_job *job;
    struct still_job *queued;
};

static int64_t elapsed_ms(const struct timespec *a, const struct timespec *b) {
    return (int64_t)(b->tv_sec - a->tv_sec) * 1000 + (int64_t)(b->tv_nsec - a->tv_nsec) / 1000000;
}

struct owe_still *owe_still_new(struct owe_wayland *wl, struct owe_egl *egl) {
    struct owe_still *s = calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->wl = wl;
    s->egl = egl;
    s->fade_ms = 250;
    return s;
}

static void still_job_join(struct owe_still *s);

void owe_still_free(struct owe_still *s) {
    if (!s) {
        return;
    }
    owe_still_unload(s);
    still_job_join(s);
    free(s);
}

static int decode_cancelled(void *opaque) {
    const atomic_bool *cancelled = opaque;
    return cancelled && atomic_load(cancelled);
}

/* Convert with the image's own matrix and range. swscale otherwise assumes
 * its defaults, and with its fast rounding a lossy WebP comes out about a
 * level darker than libwebp, the shell, or mpv show the same image, so a
 * still fading over them visibly shifts colour. */
static void set_colorspace(struct SwsContext *sws, const AVFrame *frame) {
    const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(frame->format);
    int *inv_table;
    int *table;
    int src_range;
    int dst_range;
    int brightness;
    int contrast;
    int saturation;
    if (!desc || (desc->flags & AV_PIX_FMT_FLAG_RGB)) {
        return;
    }
    if (sws_getColorspaceDetails(sws, &inv_table, &src_range, &table, &dst_range, &brightness,
                                 &contrast, &saturation) < 0) {
        OWE_WARN("still colourspace not applied, using swscale defaults");
        return;
    }
    if (frame->colorspace != AVCOL_SPC_UNSPECIFIED) {
        inv_table = (int *)sws_getCoefficients(frame->colorspace);
    }
    if (frame->color_range != AVCOL_RANGE_UNSPECIFIED) {
        src_range = frame->color_range == AVCOL_RANGE_JPEG;
    }
    if (sws_setColorspaceDetails(sws, inv_table, src_range, table, dst_range, brightness,
                                 contrast, saturation) < 0) {
        OWE_WARN("still colourspace not applied, using swscale defaults");
    }
}

static enum AVPixelFormat normalize_yuvj(enum AVPixelFormat fmt, enum AVColorRange *range) {
    switch (fmt) {
    case AV_PIX_FMT_YUVJ420P:
        *range = AVCOL_RANGE_JPEG;
        return AV_PIX_FMT_YUV420P;
    case AV_PIX_FMT_YUVJ422P:
        *range = AVCOL_RANGE_JPEG;
        return AV_PIX_FMT_YUV422P;
    case AV_PIX_FMT_YUVJ444P:
        *range = AVCOL_RANGE_JPEG;
        return AV_PIX_FMT_YUV444P;
    case AV_PIX_FMT_YUVJ440P:
        *range = AVCOL_RANGE_JPEG;
        return AV_PIX_FMT_YUV440P;
    default:
        return fmt;
    }
}

static int worker_threads(void) {
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    return cores > 4 ? 4 : (int)(cores > 1 ? cores : 1);
}

/* Check every alpha byte once in the worker, so the renderer knows when a
 * frame of this still lets the compositor skip what is below the surface. */
static bool rgba_opaque(const uint8_t *rgba, int w, int h) {
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; i++) {
        if (rgba[i * 4 + 3] != 255) return false;
    }
    return true;
}

static int decode_first_frame(const char *path, int max_w, int max_h, uint8_t **rgba_out,
                              int *w_out, int *h_out, bool *opaque_out,
                              atomic_bool *cancelled) {
    AVFormatContext *fmt = NULL;
    AVCodecContext *dec = NULL;
    const AVCodec *codec = NULL;
    AVFrame *frame = NULL;
    AVFrame *rgb = NULL;
    AVPacket *pkt = NULL;
    struct SwsContext *sws = NULL;
    int video_stream = -1;
    int rc = -1;
    int threads = worker_threads();
    unsigned int i;
    fmt = avformat_alloc_context();
    if (!fmt) return -1;
    fmt->interrupt_callback = (AVIOInterruptCB){decode_cancelled, cancelled};
    if (avformat_open_input(&fmt, path, NULL, NULL) < 0) {
        OWE_ERROR("avformat_open_input failed: %s", path);
        return -1;
    }
    /* Image demuxers name the codec when they open the file. The stream probe
     * decodes the whole image once more, so it runs only when the codec is
     * still unknown. */
    for (int probe = 0; probe < 2 && video_stream < 0; probe++) {
        if (probe == 1 && avformat_find_stream_info(fmt, NULL) < 0) {
            avformat_close_input(&fmt);
            return -1;
        }
        for (i = 0; i < fmt->nb_streams; i++) {
            if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                fmt->streams[i]->codecpar->codec_id != AV_CODEC_ID_NONE) {
                video_stream = (int)i;
                break;
            }
        }
    }
    if (video_stream < 0) {
        avformat_close_input(&fmt);
        return -1;
    }
    codec = avcodec_find_decoder(fmt->streams[video_stream]->codecpar->codec_id);
    if (!codec) {
        avformat_close_input(&fmt);
        return -1;
    }
    dec = avcodec_alloc_context3(codec);
    if (!dec) {
        avformat_close_input(&fmt);
        return -1;
    }
    if (avcodec_parameters_to_context(dec, fmt->streams[video_stream]->codecpar) < 0) {
        goto done;
    }
    dec->max_pixels = 64 * 1024 * 1024;
    dec->thread_count = threads;
    if (avcodec_open2(dec, codec, NULL) < 0) {
        goto done;
    }
    frame = av_frame_alloc();
    rgb = av_frame_alloc();
    pkt = av_packet_alloc();
    if (!frame || !rgb || !pkt) {
        goto done;
    }
    for (;;) {
        if (decode_cancelled(cancelled)) goto done;
        int read_rc = av_read_frame(fmt, pkt);
        int send_rc;
        if (read_rc < 0) {
            break;
        }
        if (pkt->stream_index != video_stream) {
            av_packet_unref(pkt);
            continue;
        }
        send_rc = avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        if (send_rc == AVERROR(EAGAIN)) {
            continue;
        }
        if (send_rc < 0) {
            break;
        }
        if (avcodec_receive_frame(dec, frame) == 0) {
            break;
        }
    }
    if (frame->width <= 0 || frame->height <= 0) {
        /* PNG, AVIF, and other delayed decoders hold the frame until the
         * decoder is flushed with a NULL packet. */
        if (avcodec_send_packet(dec, NULL) == 0) {
            avcodec_receive_frame(dec, frame);
        }
    }
    if (decode_cancelled(cancelled) || frame->width <= 0 || frame->height <= 0) {
        goto done;
    }
    {
        int tw = frame->width;
        int th = frame->height;
        const AVPixFmtDescriptor *src_desc;
        bool has_alpha;
        frame->format = normalize_yuvj(frame->format, &frame->color_range);
        src_desc = av_pix_fmt_desc_get(frame->format);
        has_alpha = !src_desc || (src_desc->flags & (AV_PIX_FMT_FLAG_ALPHA | AV_PIX_FMT_FLAG_PAL));
        if (max_w > 0 && max_h > 0 && (tw > max_w || th > max_h)) {
            /* Decode for the cover crop, not for the output bounds. The shader
             * crops the center to cover, so the visible region needs output
             * resolution even when one source dimension is larger than the
             * output. */
            double sx = (double)max_w / (double)tw;
            double sy = (double)max_h / (double)th;
            double s = sx > sy ? sx : sy;
            if (s > 1.0) {
                s = 1.0;
            }
            tw = (int)(tw * s);
            th = (int)(th * s);
            if (tw < 1) {
                tw = 1;
            }
            if (th < 1) {
                th = 1;
            }
        }
        sws = sws_alloc_context();
        if (!sws) {
            goto done;
        }
        av_opt_set_int(sws, "srcw", frame->width, 0);
        av_opt_set_int(sws, "srch", frame->height, 0);
        av_opt_set_int(sws, "src_format", frame->format, 0);
        av_opt_set_int(sws, "dstw", tw, 0);
        av_opt_set_int(sws, "dsth", th, 0);
        av_opt_set_int(sws, "dst_format", AV_PIX_FMT_RGBA, 0);
        av_opt_set_int(sws, "sws_flags",
                       SWS_BILINEAR | SWS_ACCURATE_RND | SWS_FULL_CHR_H_INT, 0);
        av_opt_set_int(sws, "threads",
                       (int64_t)frame->width * frame->height >= 512 * 1024 ? threads : 1, 0);
        if (sws_init_context(sws, NULL, NULL) < 0) {
            goto done;
        }
        set_colorspace(sws, frame);
        rgb->format = AV_PIX_FMT_RGBA;
        rgb->width = tw;
        rgb->height = th;
        if (av_frame_get_buffer(rgb, 0) < 0) {
            goto done;
        }
        if (decode_cancelled(cancelled)) goto done;
        if (sws_scale_frame(sws, rgb, frame) < 0) {
            goto done;
        }
        {
            size_t row_bytes = (size_t)rgb->width * 4;
            size_t total_bytes = row_bytes * (size_t)rgb->height;
            uint8_t *buf = malloc(total_bytes);
            if (!buf) {
                goto done;
            }
            if (rgb->linesize[0] == (int)row_bytes) {
                memcpy(buf, rgb->data[0], total_bytes);
            } else {
                /* FFmpeg pads each row to its own alignment. GL expects tightly
                 * packed rows, so copy row by row when padded. */
                for (int y = 0; y < rgb->height; y++) {
                    memcpy(buf + (size_t)y * row_bytes,
                           rgb->data[0] + (size_t)y * rgb->linesize[0], row_bytes);
                }
            }
            *rgba_out = buf;
            *w_out = rgb->width;
            *h_out = rgb->height;
            if (opaque_out) {
                *opaque_out = has_alpha ? rgba_opaque(buf, rgb->width, rgb->height) : true;
            }
            rc = 0;
        }
    }
done:
    if (sws) {
        sws_freeContext(sws);
    }
    if (pkt) {
        av_packet_free(&pkt);
    }
    if (frame) {
        av_frame_free(&frame);
    }
    if (rgb) {
        av_frame_free(&rgb);
    }
    if (dec) {
        avcodec_free_context(&dec);
    }
    if (fmt) {
        avformat_close_input(&fmt);
    }
    return rc;
}

static void *still_job_main(void *arg) {
    struct still_job *job = arg;
    job->rc = decode_first_frame(job->path, job->max_w, job->max_h, &job->rgba, &job->w,
                                 &job->h, &job->opaque, &job->cancelled);
    {
        char c = 'x';
        while (write(job->done_fd[1], &c, 1) < 0 && errno == EINTR) {}
    }
    return NULL;
}

static void job_free(struct still_job *job) {
    if (!job) return;
    close(job->done_fd[0]);
    close(job->done_fd[1]);
    free(job->rgba);
    free(job);
}

static void still_job_release(struct owe_still *s) {
    job_free(s->job);
    s->job = NULL;
}

/* Only shutdown waits for a decoder. Replacements queue the newest request,
 * cancel the old one and reap it from its completion pipe on the event loop. */
static void still_job_join(struct owe_still *s) {
    if (!s->job) return;
    if (!s->job->ready) pthread_join(s->job->thread, NULL);
    still_job_release(s);
}

int owe_still_start(struct owe_still *s, const char *path, int max_w, int max_h) {
    if (!s || !path || !*path) return -1;
    struct still_job *job = calloc(1, sizeof(*job));
    if (!job) return -1;
    atomic_init(&job->cancelled, false);
    if (pipe2(job->done_fd, O_CLOEXEC | O_NONBLOCK) != 0) {
        free(job);
        return -1;
    }
    snprintf(job->path, sizeof(job->path), "%s", path);
    job->max_w = max_w;
    job->max_h = max_h;
    if (s->job && s->job->ready) still_job_release(s);
    if (s->job) {
        atomic_store(&s->job->cancelled, true);
        job_free(s->queued);
        s->queued = job;
    } else {
        if (pthread_create(&job->thread, NULL, still_job_main, job) != 0) {
            job_free(job);
            return -1;
        }
        s->job = job;
    }
    return 0;
}

int owe_still_fd(struct owe_still *s) {
    return s && s->job ? s->job->done_fd[0] : -1;
}

bool owe_still_busy(struct owe_still *s) {
    return s && s->job != NULL;
}

bool owe_still_transition_waiting(struct owe_still *s) {
    if (!s || !s->fade_out || !s->job) return false;
    if (atomic_load(&s->job->cancelled) && !s->queued) return false;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (elapsed_ms(&s->requested_at, &now) < 1000) return true;
    /* An optional image must not block video playback indefinitely. */
    OWE_WARN("Transition image timed out, showing video: %s",
             s->queued ? s->queued->path : s->job->path);
    owe_still_unload(s);
    return false;
}

int owe_still_decoded_max(struct owe_still *s, int *w, int *h) {
    if (!s) {
        return -1;
    }
    if (w) {
        *w = s->max_w;
    }
    if (h) {
        *h = s->max_h;
    }
    return 0;
}

void owe_still_cancel(struct owe_still *s) {
    if (!s) return;
    job_free(s->queued);
    s->queued = NULL;
    if (s->job) {
        atomic_store(&s->job->cancelled, true);
        if (s->job->ready) still_job_release(s);
    }
}

int owe_still_poll(struct owe_still *s) {
    struct still_job *job;
    owe_output_t *outs;
    unsigned int tex;
    if (!s || !s->job) {
        return 0;
    }
    job = s->job;
    if (!job->ready) {
        char c;
        ssize_t n = read(job->done_fd[0], &c, 1);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return 0;
            }
            OWE_ERROR("still job read failed");
            still_job_join(s);
            return -1;
        }
        pthread_join(job->thread, NULL);
        job->ready = 1;
        if (atomic_load(&job->cancelled)) {
            still_job_release(s);
            s->job = s->queued;
            s->queued = NULL;
            if (s->job && pthread_create(&s->job->thread, NULL, still_job_main, s->job) != 0) {
                still_job_release(s);
                return -1;
            }
            return 0;
        }
        if (job->rc != 0 || !job->rgba) {
            OWE_ERROR("still decode failed: %s", job->path);
            still_job_release(s);
            return -1;
        }
        job->ready = 1;
    }
    outs = owe_wayland_outputs(s->wl);
    while (outs && !outs->egl_surface) outs = outs->next;
    if (!outs) {
        /* Keep the decoded frame until an output can take the upload. */
        return 0;
    }
    if (owe_egl_prepare_output(s->egl, outs) != 0) {
        still_job_release(s);
        return -1;
    }
    tex = owe_egl_tex_from_rgba(s->egl, job->rgba, job->w, job->h);
    if (!tex) {
        OWE_ERROR("still texture upload failed");
        still_job_release(s);
        return -1;
    }
    if (s->tex) {
        owe_egl_tex_free(s->egl, s->tex);
    }
    s->tex = tex;
    s->tex_w = job->w;
    s->tex_h = job->h;
    s->opaque = job->opaque;
    s->fade_started = false;
    s->max_w = job->max_w;
    s->max_h = job->max_h;
    snprintf(s->path, sizeof(s->path), "%s", job->path);
    clock_gettime(CLOCK_MONOTONIC, &s->loaded_at);
    OWE_INFO("still loaded %s (%dx%d)", s->path, s->tex_w, s->tex_h);
    still_job_release(s);
    owe_app_request_render();
    return 1;
}

void owe_still_unload(struct owe_still *s) {
    if (!s) {
        return;
    }
    owe_still_cancel(s);
    if (s->tex && s->egl) {
        if (owe_egl_make_current(s->egl) == 0) owe_egl_tex_free(s->egl, s->tex);
    }
    s->tex = 0;
    s->fade_out = false;
    s->fade_in = false;
    s->fade_started = false;
    s->held = false;
    s->path[0] = '\0';
}

bool owe_still_has_image(struct owe_still *s) {
    return s && s->tex != 0;
}

const char *owe_still_path(struct owe_still *s) {
    return s ? s->path : "";
}

/* Returns true when the frame is the last frame of the fade. The alpha and the
 * result come from 1 clock read, so they cannot disagree at the fade end. */
bool owe_still_render_output(struct owe_still *s, struct owe_output *out) {
    struct timespec now;
    float alpha = 1.0f;
    bool last = true;
    if (!s || !s->tex || !out) {
        return true;
    }
    if (s->fade_ms > 0) {
        int64_t ms;
        clock_gettime(CLOCK_MONOTONIC, &now);
        ms = elapsed_ms(&s->loaded_at, &now);
        last = ms >= s->fade_ms;
        if (s->fade_out) {
            alpha = ms < s->fade_ms ? 1.0f - (float)ms / (float)s->fade_ms : 0.0f;
        } else if (ms < s->fade_ms) {
            alpha = (float)ms / (float)s->fade_ms;
        }
    } else if (s->fade_out) {
        alpha = 0.0f;
    }
    owe_egl_draw_texture(s->egl, out, s->tex, alpha, s->tex_w, s->tex_h);
    return last;
}

void owe_still_render_opaque(struct owe_still *s, struct owe_output *out) {
    if (!s || !s->tex || !out) {
        return;
    }
    owe_egl_draw_texture(s->egl, out, s->tex, 1.0f, s->tex_w, s->tex_h);
}

/* Blend a fading still over whatever is already in the framebuffer. Returns
 * true when the frame is the last frame of the fade. */
bool owe_still_render_overlay(struct owe_still *s, struct owe_output *out, bool draw) {
    struct timespec now;
    float alpha = 1.0f;
    bool last = true;
    if (!s || !s->tex || !out) {
        return true;
    }
    if (s->held) {
        if (draw) owe_egl_draw_texture_overlay(s->egl, out, s->tex, 1.0f, s->tex_w, s->tex_h);
        return true;
    }
    /* Decode and output delays must not consume the visible transition. */
    if (!s->fade_started) {
        clock_gettime(CLOCK_MONOTONIC, &s->loaded_at);
        s->fade_started = true;
    }
    if (s->fade_ms > 0) {
        int64_t ms;
        clock_gettime(CLOCK_MONOTONIC, &now);
        ms = elapsed_ms(&s->loaded_at, &now);
        last = ms >= s->fade_ms;
        if (s->fade_in) {
            alpha = ms < s->fade_ms ? (float)ms / (float)s->fade_ms : 1.0f;
        } else {
            alpha = ms < s->fade_ms ? 1.0f - (float)ms / (float)s->fade_ms : 0.0f;
        }
    } else {
        alpha = s->fade_in ? 1.0f : 0.0f;
    }
    if (draw) owe_egl_draw_texture_overlay(s->egl, out, s->tex, alpha, s->tex_w, s->tex_h);
    return last;
}

void owe_still_set_fade_ms(struct owe_still *s, int ms) {
    if (s) {
        s->fade_ms = ms;
    }
}

/* Draw the decoded still over the incoming video and fade it out, so a still
 * to video switch keeps the wallpaper transition instead of a hard cut. */
void owe_still_set_fade_out(struct owe_still *s, int ms) {
    if (s) {
        s->fade_out = true;
        s->fade_in = false;
        s->fade_started = false;
        s->held = false;
        s->fade_ms = ms;
        clock_gettime(CLOCK_MONOTONIC, &s->requested_at);
    }
}

/* Keep the still opaque over the video while another surface still covers the
 * renderer. The fade starts at the first draw after the release. */
bool owe_still_held(struct owe_still *s) {
    return s && s->held;
}

void owe_still_set_held(struct owe_still *s, bool held) {
    if (s) {
        s->held = held;
    }
}

/* Fade the still over the held final video frame. Once fully opaque it stays
 * resident until the shell background has reclaimed the layer. */
void owe_still_set_fade_in(struct owe_still *s, int ms) {
    if (s) {
        s->fade_out = false;
        s->fade_in = true;
        s->fade_started = false;
        s->fade_ms = ms;
        clock_gettime(CLOCK_MONOTONIC, &s->requested_at);
    }
}

bool owe_still_fade_done(struct owe_still *s) {
    struct timespec now;
    if (!s || !s->tex || (!s->fade_out && !s->fade_in) || !s->fade_started) {
        return false;
    }
    if (s->fade_ms <= 0) {
        return true;
    }
    clock_gettime(CLOCK_MONOTONIC, &now);
    return elapsed_ms(&s->loaded_at, &now) >= s->fade_ms;
}

bool owe_still_fades_out(struct owe_still *s) {
    return s && s->fade_out;
}

bool owe_still_needs_frames(struct owe_still *s) {
    struct timespec now;
    if (!s || !s->tex || s->fade_ms <= 0 || s->held) {
        return false;
    }
    if ((s->fade_out || s->fade_in) && !s->fade_started) return true;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return elapsed_ms(&s->loaded_at, &now) < s->fade_ms;
}

bool owe_still_opaque(struct owe_still *s) {
    return s && s->tex && s->opaque;
}
