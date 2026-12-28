#include "transcode.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include "log.h"
#include "owe_spawn.h"
#include "xdg.h"
#include "yyjson.h"

#define VIDEO_MAX_DURATION_SEC 300.0

enum transcode_job_type {
    JOB_POSTER = 0,
    JOB_GIF = 1,
    JOB_VIDEO = 2,
};

struct owed_async_job {
    pthread_t thread;
    int event_fd;
    bool joined;
    atomic_bool cancel;
    struct owed_async_result result;
    char input[PATH_MAX];
    int type;
    int fps;
    int crf;
    int max_w;
    int max_h;
};

#define FNV_BASIS UINT64_C(1469598103934665603)
#define FNV_PRIME UINT64_C(1099511628211)

static uint64_t fnv1a(const char *s) {
    uint64_t h = FNV_BASIS;
    while (*s) {
        h ^= (uint64_t)(unsigned char)*s++;
        h *= FNV_PRIME;
    }
    return h;
}

bool owed_transcode_file_ready(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static atomic_int g_cache_max_mb = 512;

void owed_transcode_set_cache_limit(int max_mb) {
    atomic_store(&g_cache_max_mb, max_mb);
}

struct cache_entry {
    char path[PATH_MAX];
    time_t mtime;
    off_t size;
};

static int cache_entry_cmp(const void *a, const void *b) {
    const struct cache_entry *left = a;
    const struct cache_entry *right = b;
    if (left->mtime < right->mtime) return -1;
    if (left->mtime > right->mtime) return 1;
    return 0;
}

/* Remove the oldest cache files until the budget is met. A limit of 0 or
 * less disables eviction. */
static void prune_cache(const char *keep, const char *input) {
    char dir[PATH_MAX];
    DIR *handle;
    struct dirent *entry;
    struct cache_entry *files = NULL;
    size_t count = 0;
    size_t capacity = 0;
    long long total = 0;
    long long budget;
    int max_mb = atomic_load(&g_cache_max_mb);
    if (max_mb <= 0) {
        return;
    }
    if (owe_transcode_cache_dir(dir, sizeof(dir)) != 0) {
        return;
    }
    handle = opendir(dir);
    if (!handle) {
        return;
    }
    while ((entry = readdir(handle))) {
        char path[PATH_MAX];
        struct stat st;
        if (entry->d_name[0] == '.') {
            continue;
        }
        if (strstr(entry->d_name, ".part-")) continue;
        if (snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name) >= (int)sizeof(path)) {
            continue;
        }
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        if (count == capacity) {
            size_t next = capacity ? capacity * 2 : 32;
            struct cache_entry *grown = realloc(files, next * sizeof(*files));
            if (!grown) {
                break;
            }
            files = grown;
            capacity = next;
        }
        snprintf(files[count].path, sizeof(files[count].path), "%s", path);
        files[count].mtime = st.st_mtime;
        files[count].size = st.st_size;
        total += st.st_size;
        count++;
    }
    closedir(handle);
    budget = (long long)max_mb * 1024 * 1024;
    if (total > budget && count > 0) {
        size_t i;
        qsort(files, count, sizeof(*files), cache_entry_cmp);
        for (i = 0; i < count && total > budget; i++) {
            /* The current result and its source must survive until the daemon
             * loads them. A single oversized selection may exceed the budget. */
            if ((keep && strcmp(files[i].path, keep) == 0) ||
                (input && strcmp(files[i].path, input) == 0)) continue;
            if (unlink(files[i].path) == 0) {
                total -= files[i].size;
                OWE_INFO("cache pruned %s", files[i].path);
            }
        }
    }
    free(files);
}

void owed_transcode_prune_cache(void) {
    prune_cache(NULL, NULL);
}

/* Conversion jobs time out after five minutes. A day's grace also avoids
 * interfering with an FFmpeg child left running by a just-killed daemon. */
void owed_transcode_cleanup_cache(void) {
    char path[PATH_MAX];
    if (owe_transcode_cache_dir(path, sizeof(path)) != 0) return;
    DIR *dir = opendir(path);
    if (!dir) return;
    time_t now = time(NULL);
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        struct stat st;
        if (!strstr(entry->d_name, ".part-") ||
            fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISREG(st.st_mode) || now < st.st_mtime || now - st.st_mtime < 86400) continue;
        if (unlinkat(dirfd(dir), entry->d_name, 0) == 0)
            OWE_INFO("removed abandoned conversion %s", entry->d_name);
    }
    closedir(dir);
}

static int gif_cache_path(const char *gif_path, int fps, int crf, int max_w, int max_h, char *out,
                          unsigned long out_len) {
    char dir[PATH_MAX];
    char key[PATH_MAX + 256];
    struct stat st;
    if (owe_transcode_cache_dir(dir, sizeof(dir)) != 0) {
        return -1;
    }
    if (owe_mkdir_p(dir) != 0) {
        return -1;
    }
    if (stat(gif_path, &st) != 0) {
        return -1;
    }
    snprintf(key, sizeof(key), "gif-v2|%s|%lld|%lld|%lld|%lld|%lld|%d|%d|%d|%d", gif_path,
             (long long)st.st_size, (long long)st.st_mtim.tv_sec, (long long)st.st_mtim.tv_nsec,
             (long long)st.st_ctim.tv_sec, (long long)st.st_ctim.tv_nsec, fps, crf, max_w, max_h);
    return snprintf(out, out_len, "%s/%016" PRIx64 ".mp4", dir, fnv1a(key)) < (int)out_len ? 0 : -1;
}

static ssize_t pread_chunk(int fd, unsigned char *buf, size_t len, off_t offset) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = pread(fd, buf + got, len - got, offset + (off_t)got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    return (ssize_t)got;
}

/* Names a video by its size and samples from its start, middle, and end. A
 * theme switch copies the theme's files again, so a path and its times would
 * name the same clip anew on every switch and convert it again. An MP4 keeps
 * its index of frame sizes at the start or the end, so another encode differs
 * there. */
static int video_content_id(const char *path, long long *size, uint64_t *id) {
    unsigned char buf[65536];
    struct stat st;
    uint64_t h = FNV_BASIS;
    int rc = -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return -1;
    }
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        off_t last = st.st_size > (off_t)sizeof(buf) ? st.st_size - (off_t)sizeof(buf) : 0;
        off_t at[] = {0, last / 2, last};
        rc = 0;
        for (size_t i = 0; i < sizeof(at) / sizeof(at[0]) && rc == 0; i++) {
            ssize_t n = pread_chunk(fd, buf, sizeof(buf), at[i]);
            if (n < 0) {
                rc = -1;
                break;
            }
            for (ssize_t j = 0; j < n; j++) {
                h = (h ^ buf[j]) * FNV_PRIME;
            }
        }
        *size = (long long)st.st_size;
        *id = h;
    }
    close(fd);
    return rc;
}

static int video_cache_path(const char *video_path, int crf, int max_w, int max_h, char *out,
                            unsigned long out_len) {
    char dir[PATH_MAX];
    char key[256];
    long long size;
    uint64_t id;
    if (owe_transcode_cache_dir(dir, sizeof(dir)) != 0) {
        return -1;
    }
    if (owe_mkdir_p(dir) != 0) {
        return -1;
    }
    if (video_content_id(video_path, &size, &id) != 0) {
        return -1;
    }
    snprintf(key, sizeof(key), "video-v2|%lld|%016" PRIx64 "|%d|%d|%d", size, id, crf, max_w, max_h);
    return snprintf(out, out_len, "%s/video-%016" PRIx64 ".mp4", dir, fnv1a(key)) < (int)out_len ? 0 : -1;
}

static int poster_cache_path(const char *video_path, char *out, unsigned long out_len) {
    char dir[PATH_MAX];
    char key[PATH_MAX + 256];
    struct stat st;
    if (owe_transcode_cache_dir(dir, sizeof(dir)) != 0) {
        return -1;
    }
    if (owe_mkdir_p(dir) != 0) {
        return -1;
    }
    if (stat(video_path, &st) != 0) {
        return -1;
    }
    snprintf(key, sizeof(key), "poster-v2|%s|%lld|%lld|%lld|%lld|%lld", video_path,
             (long long)st.st_size, (long long)st.st_mtim.tv_sec, (long long)st.st_mtim.tv_nsec,
             (long long)st.st_ctim.tv_sec, (long long)st.st_ctim.tv_nsec);
    return snprintf(out, out_len, "%s/poster-%016" PRIx64 ".png", dir, fnv1a(key)) < (int)out_len ? 0 : -1;
}

static int temp_output(const char *target, const char *suffix, char *tmp, size_t len) {
    if (snprintf(tmp, len, "%s.part-XXXXXX%s", target, suffix) >= (int)len) return -1;
    int fd = mkstemps(tmp, (int)strlen(suffix));
    if (fd < 0) return -1;
    close(fd);
    return 0;
}

int owed_transcode_gif_path(const char *gif_path, int fps, int crf, int max_w, int max_h,
                            char *out_mp4, unsigned long out_len) {
    return gif_cache_path(gif_path, fps, crf, max_w, max_h, out_mp4, out_len);
}

int owed_transcode_video_path(const char *video_path, int crf, int max_w, int max_h,
                              char *out_mp4, unsigned long out_len) {
    return video_cache_path(video_path, crf, max_w, max_h, out_mp4, out_len);
}

int owed_transcode_poster_path(const char *video_path, char *out_png, unsigned long out_len) {
    return poster_cache_path(video_path, out_png, out_len);
}

bool owed_transcode_video_target_size(int src_w, int src_h, int max_w, int max_h,
                                      int *dst_w, int *dst_h) {
    if (src_w <= 0 || src_h <= 0 || max_w <= 0 || max_h <= 0) {
        return false;
    }
    /* Match the renderer's PreserveAspectCrop (panscan=1.0): both dimensions
     * must exceed the output bounds before downscaling, otherwise the renderer
     * would have to upscale the cropped frame back to fill the output. */
    if (src_w <= max_w || src_h <= max_h) {
        return false;
    }
    double sx = (double)max_w / (double)src_w;
    double sy = (double)max_h / (double)src_h;
    double s = sx > sy ? sx : sy;
    if (s >= 1.0) {
        return false;
    }
    int w = (int)((double)src_w * s + 0.5);
    int h = (int)((double)src_h * s + 0.5);
    /* Round up to even dimensions for yuv420p and hardware decoders without
     * exceeding the source dimensions. */
    w = (w + 1) & ~1;
    h = (h + 1) & ~1;
    if (w > (src_w & ~1)) w = src_w & ~1;
    if (h > (src_h & ~1)) h = src_h & ~1;
    /* Keep extreme aspect ratios within H.264 Level 5.2 hardware decode bounds
     * when the display itself is at most 4K. */
    if (max_w <= 4096 && max_h <= 4096 && (w > 4096 || h > 4096)) {
        double cap = w > h ? 4096.0 / (double)w : 4096.0 / (double)h;
        w = (int)((double)w * cap + 0.5) & ~1;
        h = (int)((double)h * cap + 0.5) & ~1;
    }
    if (w < 2 || h < 2) {
        return false;
    }
    /* Skip near-matching sizes (< 10% pixel reduction) to avoid re-encoding
     * when the source barely exceeds the output. */
    if ((int64_t)w * (int64_t)h * 10 > (int64_t)src_w * (int64_t)src_h * 9) {
        return false;
    }
    if (dst_w) *dst_w = w;
    if (dst_h) *dst_h = h;
    return true;
}

static int run_gif(const owed_async_job_t *job, char *out, unsigned long out_len) {
    char cached[PATH_MAX];
    char tmp[PATH_MAX + 32];
    char vf[256];
    char fps_s[16];
    char crf_s[16];
    char threads_s[16];
    char *argv[32];
    int ai = 0;
    if (gif_cache_path(job->input, job->fps, job->crf, job->max_w, job->max_h, cached,
                       sizeof(cached)) != 0) {
        return -1;
    }
    if (owed_transcode_file_ready(cached)) {
        snprintf(out, out_len, "%s", cached);
        return 0;
    }
    snprintf(fps_s, sizeof(fps_s), "%d", job->fps);
    snprintf(crf_s, sizeof(crf_s), "%d", job->crf);
    {
        long cores = sysconf(_SC_NPROCESSORS_ONLN);
        int threads = cores > 4 ? 4 : (int)(cores > 1 ? cores : 1);
        snprintf(threads_s, sizeof(threads_s), "%d", threads);
    }
    snprintf(vf, sizeof(vf),
             "fps=%d,scale='min(iw,%d)':'min(ih,%d)':force_original_aspect_ratio=decrease:flags=lanczos,"
             "scale='max(2,trunc(iw/2)*2)':'max(2,trunc(ih/2)*2)',format=yuv420p",
             job->fps, job->max_w, job->max_h);
    argv[ai++] = "ffmpeg";
    argv[ai++] = "-y";
    argv[ai++] = "-v";
    argv[ai++] = "error";
    argv[ai++] = "-nostdin";
    argv[ai++] = "-i";
    argv[ai++] = (char *)job->input;
    argv[ai++] = "-map";
    argv[ai++] = "0:v:0";
    argv[ai++] = "-vf";
    argv[ai++] = vf;
    argv[ai++] = "-an";
    argv[ai++] = "-c:v";
    argv[ai++] = "libx264";
    argv[ai++] = "-threads";
    argv[ai++] = threads_s;
    argv[ai++] = "-preset";
    argv[ai++] = "veryfast";
    argv[ai++] = "-crf";
    argv[ai++] = crf_s;
    argv[ai++] = "-movflags";
    argv[ai++] = "+faststart";
    argv[ai++] = "-r";
    argv[ai++] = fps_s;
    if (temp_output(cached, ".mp4", tmp, sizeof(tmp)) != 0) return -1;
    argv[ai++] = tmp;
    argv[ai] = NULL;
    OWE_INFO("transcoding gif %s -> %s", job->input, cached);
    {
        char log[4096];
        if (owe_spawn_capture_cancel("ffmpeg", argv, log, sizeof(log), 300000, &job->cancel) != 0) {
            OWE_ERROR("ffmpeg gif failed: %s", log);
            unlink(tmp);
            return -1;
        }
    }
    if (atomic_load(&job->cancel) || !owed_transcode_file_ready(tmp) || rename(tmp, cached) != 0) {
        unlink(tmp);
        return -1;
    }
    snprintf(out, out_len, "%s", cached);
    OWE_INFO("gif cached %s", cached);
    prune_cache(cached, job->input);
    return 0;
}

static int run_poster(const owed_async_job_t *job, char *out, unsigned long out_len) {
    char poster[PATH_MAX];
    char tmp[PATH_MAX + 32];
    char *argv[24];
    int ai = 0;
    if (poster_cache_path(job->input, poster, sizeof(poster)) != 0) {
        return -1;
    }
    if (owed_transcode_file_ready(poster)) {
        snprintf(out, out_len, "%s", poster);
        return 0;
    }
    argv[ai++] = "ffmpeg";
    argv[ai++] = "-y";
    argv[ai++] = "-v";
    argv[ai++] = "error";
    argv[ai++] = "-nostdin";
    argv[ai++] = "-i";
    argv[ai++] = (char *)job->input;
    argv[ai++] = "-an";
    argv[ai++] = "-map";
    argv[ai++] = "0:v:0";
    argv[ai++] = "-frames:v";
    argv[ai++] = "1";
    argv[ai++] = "-vf";
    argv[ai++] = "scale=w='min(2560,iw)':h=-2";
    if (temp_output(poster, ".png", tmp, sizeof(tmp)) != 0) return -1;
    argv[ai++] = tmp;
    argv[ai] = NULL;
    {
        char log[4096];
        if (owe_spawn_capture_cancel("ffmpeg", argv, log, sizeof(log), 120000, &job->cancel) != 0) {
            OWE_ERROR("poster extract failed: %s", log);
            unlink(tmp);
            return -1;
        }
    }
    if (atomic_load(&job->cancel) || !owed_transcode_file_ready(tmp) || rename(tmp, poster) != 0) {
        unlink(tmp);
        return -1;
    }
    snprintf(out, out_len, "%s", poster);
    prune_cache(poster, job->input);
    return 0;
}

struct video_probe {
    int stream_index;
    int width;
    int height;
    bool has_audio;
    double duration;
};

static int probe_video(const char *path, struct video_probe *info, const atomic_bool *cancel) {
    char log[16384];
    char *argv[] = {
        "ffprobe",
        "-v", "error",
        "-show_entries",
        "stream=index,codec_type,width,height,sample_aspect_ratio,duration"
        ":stream_disposition=attached_pic"
        ":stream_tags=rotate"
        ":stream_side_data=rotation"
        ":format=duration",
        "-of", "json",
        (char *)path,
        NULL,
    };
    memset(info, 0, sizeof(*info));
    info->stream_index = -1;
    if (owe_spawn_capture_cancel("ffprobe", argv, log, sizeof(log), 15000, cancel) != 0) {
        OWE_WARN("ffprobe failed for %s: %s", path, log);
        return -1;
    }
    yyjson_doc *doc = yyjson_read(log, strlen(log), 0);
    if (!doc) {
        return -1;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *streams = yyjson_obj_get(root, "streams");
    bool found_video = false;
    double stream_duration = 0.0;
    if (yyjson_is_arr(streams)) {
        size_t i, n;
        yyjson_val *s;
        yyjson_arr_foreach(streams, i, n, s) {
            yyjson_val *type = yyjson_obj_get(s, "codec_type");
            if (yyjson_equals_str(type, "audio")) {
                info->has_audio = true;
                continue;
            }
            if (found_video || !yyjson_equals_str(type, "video")) {
                continue;
            }
            yyjson_val *disp = yyjson_obj_get(s, "disposition");
            if (yyjson_get_int(yyjson_obj_get(disp, "attached_pic")) != 0) {
                continue;
            }
            int w = (int)yyjson_get_int(yyjson_obj_get(s, "width"));
            int h = (int)yyjson_get_int(yyjson_obj_get(s, "height"));
            if (w <= 0 || h <= 0) {
                continue;
            }
            yyjson_val *idx = yyjson_obj_get(s, "index");
            if (yyjson_is_int(idx) && yyjson_get_sint(idx) >= 0) {
                info->stream_index = (int)yyjson_get_sint(idx);
            }
            yyjson_val *sdur = yyjson_obj_get(s, "duration");
            if (yyjson_is_str(sdur)) {
                stream_duration = strtod(yyjson_get_str(sdur), NULL);
            } else if (yyjson_is_num(sdur)) {
                stream_duration = yyjson_get_num(sdur);
            }
            yyjson_val *sar = yyjson_obj_get(s, "sample_aspect_ratio");
            if (yyjson_is_str(sar)) {
                int sn = 0, sd = 0;
                if (sscanf(yyjson_get_str(sar), "%d:%d", &sn, &sd) == 2 &&
                    sn > 0 && sd > 0 && sn != sd) {
                    w = (int)((double)w * (double)sn / (double)sd + 0.5);
                }
            }
            int rot = 0;
            yyjson_val *tags = yyjson_obj_get(s, "tags");
            yyjson_val *rtag = yyjson_obj_get(tags, "rotate");
            if (yyjson_is_str(rtag)) {
                rot = atoi(yyjson_get_str(rtag));
            } else if (yyjson_is_int(rtag)) {
                rot = (int)yyjson_get_int(rtag);
            }
            yyjson_val *side = yyjson_obj_get(s, "side_data_list");
            if (rot == 0 && yyjson_is_arr(side)) {
                size_t si, sn;
                yyjson_val *sd;
                yyjson_arr_foreach(side, si, sn, sd) {
                    yyjson_val *rv = yyjson_obj_get(sd, "rotation");
                    if (yyjson_is_num(rv)) {
                        rot = (int)yyjson_get_num(rv);
                        break;
                    }
                }
            }
            if ((abs(rot) % 180) == 90) {
                int tmp = w;
                w = h;
                h = tmp;
            }
            info->width = w;
            info->height = h;
            found_video = true;
        }
    }
    yyjson_val *fmt = yyjson_obj_get(root, "format");
    yyjson_val *dur = yyjson_obj_get(fmt, "duration");
    if (yyjson_is_str(dur)) {
        info->duration = strtod(yyjson_get_str(dur), NULL);
    } else if (yyjson_is_num(dur)) {
        info->duration = yyjson_get_num(dur);
    }
    if (!(info->duration > 0.0) && stream_duration > 0.0) {
        info->duration = stream_duration;
    }
    yyjson_doc_free(doc);
    return found_video ? 0 : -1;
}

static int run_video(const owed_async_job_t *job, char *out, unsigned long out_len) {
    char cached[PATH_MAX];
    char tmp[PATH_MAX + 32];
    char map_v[32];
    char vf[128];
    char crf_s[16];
    char threads_s[16];
    char *argv[40];
    int ai = 0;
    struct video_probe probe;
    int dst_w = 0;
    int dst_h = 0;
    if (video_cache_path(job->input, job->crf, job->max_w, job->max_h, cached,
                         sizeof(cached)) != 0) {
        return OWED_VIDEO_ERROR;
    }
    if (owed_transcode_file_ready(cached)) {
        utimensat(AT_FDCWD, cached, NULL, 0);
        snprintf(out, out_len, "%s", cached);
        return OWED_VIDEO_TRANSCODED;
    }
    if (probe_video(job->input, &probe, &job->cancel) != 0) {
        return OWED_VIDEO_ERROR;
    }
    if (atomic_load(&job->cancel)) {
        return OWED_VIDEO_ERROR;
    }
    /* Require a known positive duration within the budget so unbounded or
     * unknown-length streams never tie up the worker until timeout. */
    if (!(probe.duration > 0.0 && probe.duration <= VIDEO_MAX_DURATION_SEC)) {
        OWE_INFO("video %s has duration %.1fs (outside 0..%.0fs), keeping original",
                 job->input, probe.duration, VIDEO_MAX_DURATION_SEC);
        snprintf(out, out_len, "%s", job->input);
        return OWED_VIDEO_PASSTHROUGH;
    }
    if (!owed_transcode_video_target_size(probe.width, probe.height, job->max_w, job->max_h,
                                          &dst_w, &dst_h)) {
        snprintf(out, out_len, "%s", job->input);
        return OWED_VIDEO_PASSTHROUGH;
    }
    snprintf(crf_s, sizeof(crf_s), "%d", job->crf);
    {
        long cores = sysconf(_SC_NPROCESSORS_ONLN);
        int threads = cores > 4 ? 4 : (int)(cores > 1 ? cores : 1);
        snprintf(threads_s, sizeof(threads_s), "%d", threads);
    }
    if (probe.stream_index >= 0) {
        snprintf(map_v, sizeof(map_v), "0:%d", probe.stream_index);
    } else {
        snprintf(map_v, sizeof(map_v), "0:V:0");
    }
    snprintf(vf, sizeof(vf), "scale=%d:%d:flags=lanczos,setsar=1,format=yuv420p", dst_w, dst_h);
    argv[ai++] = "ffmpeg";
    argv[ai++] = "-y";
    argv[ai++] = "-v";
    argv[ai++] = "error";
    argv[ai++] = "-nostdin";
    argv[ai++] = "-i";
    argv[ai++] = (char *)job->input;
    argv[ai++] = "-map";
    argv[ai++] = map_v;
    if (probe.has_audio) {
        argv[ai++] = "-map";
        argv[ai++] = "0:a:0";
    }
    argv[ai++] = "-vf";
    argv[ai++] = vf;
    argv[ai++] = "-c:v";
    argv[ai++] = "libx264";
    argv[ai++] = "-threads";
    argv[ai++] = threads_s;
    argv[ai++] = "-preset";
    argv[ai++] = "veryfast";
    argv[ai++] = "-crf";
    argv[ai++] = crf_s;
    /* Disabling B-frames keeps the H.264 DPB at 1 reference frame (vs 4-16),
     * cutting hardware decoder VRAM pools and keeping PTS at 0 for EDL loops. */
    argv[ai++] = "-bf";
    argv[ai++] = "0";
    if (probe.has_audio) {
        argv[ai++] = "-c:a";
        argv[ai++] = "aac";
        argv[ai++] = "-b:a";
        argv[ai++] = "192k";
    } else {
        argv[ai++] = "-an";
    }
    argv[ai++] = "-movflags";
    argv[ai++] = "+faststart";
    if (temp_output(cached, ".mp4", tmp, sizeof(tmp)) != 0) return OWED_VIDEO_ERROR;
    argv[ai++] = tmp;
    argv[ai] = NULL;
    OWE_INFO("downscaling video %s (%dx%d -> %dx%d) -> %s",
             job->input, probe.width, probe.height, dst_w, dst_h, cached);
    {
        char log[4096];
        if (owe_spawn_capture_cancel("ffmpeg", argv, log, sizeof(log), 300000, &job->cancel) != 0) {
            OWE_ERROR("ffmpeg video downscale failed: %s", log);
            unlink(tmp);
            return OWED_VIDEO_ERROR;
        }
    }
    if (atomic_load(&job->cancel) || !owed_transcode_file_ready(tmp) || rename(tmp, cached) != 0) {
        unlink(tmp);
        return OWED_VIDEO_ERROR;
    }
    snprintf(out, out_len, "%s", cached);
    OWE_INFO("video cached %s (%dx%d)", cached, dst_w, dst_h);
    prune_cache(cached, job->input);
    return OWED_VIDEO_TRANSCODED;
}

int owed_transcode_gif(const char *gif_path, int fps, int crf, int max_w, int max_h,
                       char *out_mp4, unsigned long out_len) {
    owed_async_job_t job;
    memset(&job, 0, sizeof(job));
    atomic_init(&job.cancel, false);
    job.type = JOB_GIF;
    job.fps = fps;
    job.crf = crf;
    job.max_w = max_w;
    job.max_h = max_h;
    snprintf(job.input, sizeof(job.input), "%s", gif_path);
    return run_gif(&job, out_mp4, out_len);
}

int owed_transcode_video(const char *video_path, int crf, int max_w, int max_h,
                         char *out_mp4, unsigned long out_len) {
    owed_async_job_t job;
    memset(&job, 0, sizeof(job));
    atomic_init(&job.cancel, false);
    job.type = JOB_VIDEO;
    job.crf = crf;
    job.max_w = max_w;
    job.max_h = max_h;
    snprintf(job.input, sizeof(job.input), "%s", video_path);
    return run_video(&job, out_mp4, out_len);
}

int owed_transcode_poster(const char *video_path, char *out_png, unsigned long out_len) {
    owed_async_job_t job;
    memset(&job, 0, sizeof(job));
    atomic_init(&job.cancel, false);
    job.type = JOB_POSTER;
    snprintf(job.input, sizeof(job.input), "%s", video_path);
    return run_poster(&job, out_png, out_len);
}

static void *job_main(void *arg) {
    owed_async_job_t *job = arg;
    if (job->type == JOB_GIF) {
        job->result.ok = run_gif(job, job->result.out, sizeof(job->result.out)) == 0;
        job->result.passthrough = false;
    } else if (job->type == JOB_VIDEO) {
        int rc = run_video(job, job->result.out, sizeof(job->result.out));
        job->result.ok = rc >= 0;
        job->result.passthrough = rc == OWED_VIDEO_PASSTHROUGH;
    } else {
        job->result.ok = run_poster(job, job->result.out, sizeof(job->result.out)) == 0;
        job->result.passthrough = false;
    }
    uint64_t done = 1;
    while (write(job->event_fd, &done, sizeof(done)) < 0 && errno == EINTR) {}
    return NULL;
}

owed_async_job_t *owed_async_gif(const char *gif_path, int fps, int crf, int max_w, int max_h) {
    owed_async_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        return NULL;
    }
    job->event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (job->event_fd < 0) {
        free(job);
        return NULL;
    }
    atomic_init(&job->cancel, false);
    job->type = JOB_GIF;
    job->fps = fps;
    job->crf = crf;
    job->max_w = max_w;
    job->max_h = max_h;
    snprintf(job->input, sizeof(job->input), "%s", gif_path);
    if (pthread_create(&job->thread, NULL, job_main, job) != 0) {
        close(job->event_fd);
        free(job);
        return NULL;
    }
    return job;
}

owed_async_job_t *owed_async_video(const char *video_path, int crf, int max_w, int max_h) {
    owed_async_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        return NULL;
    }
    job->event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (job->event_fd < 0) {
        free(job);
        return NULL;
    }
    atomic_init(&job->cancel, false);
    job->type = JOB_VIDEO;
    job->crf = crf;
    job->max_w = max_w;
    job->max_h = max_h;
    snprintf(job->input, sizeof(job->input), "%s", video_path);
    if (pthread_create(&job->thread, NULL, job_main, job) != 0) {
        close(job->event_fd);
        free(job);
        return NULL;
    }
    return job;
}

owed_async_job_t *owed_async_poster(const char *video_path) {
    owed_async_job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        return NULL;
    }
    job->event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (job->event_fd < 0) {
        free(job);
        return NULL;
    }
    atomic_init(&job->cancel, false);
    job->type = JOB_POSTER;
    snprintf(job->input, sizeof(job->input), "%s", video_path);
    if (pthread_create(&job->thread, NULL, job_main, job) != 0) {
        close(job->event_fd);
        free(job);
        return NULL;
    }
    return job;
}

int owed_async_job_fd(owed_async_job_t *job) {
    return job ? job->event_fd : -1;
}

const char *owed_async_job_input(owed_async_job_t *job) {
    return job ? job->input : "";
}

int owed_async_job_finish(owed_async_job_t *job, struct owed_async_result *result) {
    uint64_t done;
    if (!job || !result) {
        return -1;
    }
    if (read(job->event_fd, &done, sizeof(done)) != sizeof(done)) return -1;
    pthread_join(job->thread, NULL);
    job->joined = true;
    *result = job->result;
    return 0;
}

void owed_async_job_free(owed_async_job_t *job) {
    if (!job) {
        return;
    }
    if (!job->joined) {
        atomic_store(&job->cancel, true);
        pthread_join(job->thread, NULL);
    }
    close(job->event_fd);
    free(job);
}
