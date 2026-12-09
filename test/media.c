#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "owe_spawn.h"
#include "transcode.h"
#include "xdg.h"
#include "yyjson.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

int main(void) {
    char root[] = "/tmp/owe-media-XXXXXX";
    CHECK(mkdtemp(root));
    CHECK(setenv("XDG_CACHE_HOME", root, 1) == 0);
    char input[512], log[8192];
    snprintf(input, sizeof(input), "%s/tiny \"quote\".gif", root);
    char *generate[] = {"ffmpeg", "-v", "error", "-nostdin", "-f", "lavfi", "-i",
                        "testsrc=size=31x23:rate=10:duration=1", "-threads", "1", input, NULL};
    CHECK(owe_spawn_capture("ffmpeg", generate, log, sizeof(log), 15000) == 0);
    owed_async_job_t *job = owed_async_gif(input, 20, 20, 640, 360);
    CHECK(job);
    struct pollfd fd = {.fd = owed_async_job_fd(job), .events = POLLIN};
    CHECK(poll(&fd, 1, 15000) == 1);
    struct owed_async_result result;
    CHECK(owed_async_job_finish(job, &result) == 0 && result.ok);
    owed_async_job_free(job);
    char *probe[] = {"ffprobe", "-v", "error", "-show_entries", "stream=codec_name,codec_type,width,height",
                    "-of", "json", result.out, NULL};
    CHECK(owe_spawn_capture("ffprobe", probe, log, sizeof(log), 5000) == 0);
    yyjson_doc *doc = yyjson_read(log, strlen(log), 0);
    CHECK(doc);
    yyjson_val *streams = yyjson_obj_get(yyjson_doc_get_root(doc), "streams");
    CHECK(yyjson_arr_size(streams) == 1);
    yyjson_val *video = yyjson_arr_get(streams, 0);
    CHECK(yyjson_equals_str(yyjson_obj_get(video, "codec_name"), "h264"));
    CHECK(yyjson_get_int(yyjson_obj_get(video, "width")) == 30);
    CHECK(yyjson_get_int(yyjson_obj_get(video, "height")) == 22);
    yyjson_doc_free(doc);
    job = owed_async_poster(result.out);
    CHECK(job);
    fd = (struct pollfd){.fd = owed_async_job_fd(job), .events = POLLIN};
    CHECK(poll(&fd, 1, 15000) == 1);
    CHECK(owed_async_job_finish(job, &result) == 0 && result.ok);
    owed_async_job_free(job);
    CHECK(owed_transcode_file_ready(result.out));
    {
        /* Real video downscaling: oversized 3:2 source downscales to cover 640x360
         * (640x428 even, h264, yuv420p, 0 B-frames), hits cache on repeat, uses
         * distinct cache keys per cap, and passes through when source fits cap. */
        char vid_large[512], vid_small[512], vid_audio[512], cached_640[4096], cached_960[4096];
        struct stat st1, st2;
        snprintf(vid_large, sizeof(vid_large), "%s/large.mp4", root);
        snprintf(vid_small, sizeof(vid_small), "%s/small.mp4", root);
        snprintf(vid_audio, sizeof(vid_audio), "%s/with-audio.mp4", root);
        char *gen_large[] = {"ffmpeg", "-y", "-v", "error", "-nostdin", "-f", "lavfi", "-i",
                             "testsrc2=size=1280x854:rate=24:duration=1", "-c:v", "libx264",
                             "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-threads", "1",
                             vid_large, NULL};
        CHECK(owe_spawn_capture("ffmpeg", gen_large, log, sizeof(log), 15000) == 0);
        char *gen_small[] = {"ffmpeg", "-y", "-v", "error", "-nostdin", "-f", "lavfi", "-i",
                             "testsrc2=size=320x240:rate=24:duration=1", "-c:v", "libx264",
                             "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-threads", "1",
                             vid_small, NULL};
        CHECK(owe_spawn_capture("ffmpeg", gen_small, log, sizeof(log), 15000) == 0);
        char *gen_audio[] = {"ffmpeg", "-y", "-v", "error", "-nostdin",
                             "-f", "lavfi", "-i", "testsrc2=size=1280x720:rate=24:duration=1",
                             "-f", "lavfi", "-i", "sine=frequency=440:duration=1",
                             "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
                             "-c:a", "aac", "-threads", "1", vid_audio, NULL};
        CHECK(owe_spawn_capture("ffmpeg", gen_audio, log, sizeof(log), 15000) == 0);

        job = owed_async_video(vid_large, 18, 640, 360);
        CHECK(job);
        fd = (struct pollfd){.fd = owed_async_job_fd(job), .events = POLLIN};
        CHECK(poll(&fd, 1, 20000) == 1);
        CHECK(owed_async_job_finish(job, &result) == 0 && result.ok && !result.passthrough);
        owed_async_job_free(job);
        CHECK(owed_transcode_file_ready(result.out));
        snprintf(cached_640, sizeof(cached_640), "%s", result.out);
        CHECK(stat(cached_640, &st1) == 0);

        char *probe_v[] = {"ffprobe", "-v", "error", "-show_entries",
                           "stream=codec_name,codec_type,pix_fmt,width,height,has_b_frames",
                           "-of", "json", cached_640, NULL};
        CHECK(owe_spawn_capture("ffprobe", probe_v, log, sizeof(log), 5000) == 0);
        doc = yyjson_read(log, strlen(log), 0);
        CHECK(doc);
        streams = yyjson_obj_get(yyjson_doc_get_root(doc), "streams");
        CHECK(yyjson_arr_size(streams) == 1);
        video = yyjson_arr_get(streams, 0);
        CHECK(yyjson_equals_str(yyjson_obj_get(video, "codec_name"), "h264"));
        CHECK(yyjson_equals_str(yyjson_obj_get(video, "pix_fmt"), "yuv420p"));
        CHECK(yyjson_get_int(yyjson_obj_get(video, "width")) == 640);
        CHECK(yyjson_get_int(yyjson_obj_get(video, "height")) == 428);
        CHECK(yyjson_get_int(yyjson_obj_get(video, "has_b_frames")) == 0);
        yyjson_doc_free(doc);

        /* Second call hits the existing cached file (same inode). */
        CHECK(owed_transcode_video(vid_large, 18, 640, 360, cached_960, sizeof(cached_960)) ==
              OWED_VIDEO_TRANSCODED);
        CHECK(strcmp(cached_960, cached_640) == 0);
        CHECK(stat(cached_960, &st2) == 0 && st2.st_ino == st1.st_ino);

        /* Larger output cap produces a distinct cache file at the larger cover size. */
        CHECK(owed_transcode_video(vid_large, 18, 960, 540, cached_960, sizeof(cached_960)) ==
              OWED_VIDEO_TRANSCODED);
        CHECK(strcmp(cached_960, cached_640) != 0);
        char *probe_960[] = {"ffprobe", "-v", "error", "-show_entries",
                             "stream=width,height", "-of", "json", cached_960, NULL};
        CHECK(owe_spawn_capture("ffprobe", probe_960, log, sizeof(log), 5000) == 0);
        doc = yyjson_read(log, strlen(log), 0);
        CHECK(doc);
        video = yyjson_arr_get(yyjson_obj_get(yyjson_doc_get_root(doc), "streams"), 0);
        CHECK(yyjson_get_int(yyjson_obj_get(video, "width")) == 960);
        CHECK(yyjson_get_int(yyjson_obj_get(video, "height")) == 642);
        yyjson_doc_free(doc);

        /* Small video fits within 640x360: passthrough, returns original path. */
        job = owed_async_video(vid_small, 18, 640, 360);
        CHECK(job);
        fd = (struct pollfd){.fd = owed_async_job_fd(job), .events = POLLIN};
        CHECK(poll(&fd, 1, 15000) == 1);
        CHECK(owed_async_job_finish(job, &result) == 0 && result.ok && result.passthrough);
        CHECK(strcmp(result.out, vid_small) == 0);
        owed_async_job_free(job);

        /* Video with audio preserves its audio stream while downscaling video. */
        CHECK(owed_transcode_video(vid_audio, 18, 640, 360, cached_960, sizeof(cached_960)) ==
              OWED_VIDEO_TRANSCODED);
        char *probe_a[] = {"ffprobe", "-v", "error", "-show_entries",
                           "stream=codec_type,codec_name,width,height", "-of", "json",
                           cached_960, NULL};
        CHECK(owe_spawn_capture("ffprobe", probe_a, log, sizeof(log), 5000) == 0);
        doc = yyjson_read(log, strlen(log), 0);
        CHECK(doc);
        streams = yyjson_obj_get(yyjson_doc_get_root(doc), "streams");
        CHECK(yyjson_arr_size(streams) == 2);
        video = yyjson_arr_get(streams, 0);
        yyjson_val *audio = yyjson_arr_get(streams, 1);
        CHECK(yyjson_equals_str(yyjson_obj_get(video, "codec_type"), "video"));
        CHECK(yyjson_get_int(yyjson_obj_get(video, "width")) == 640);
        CHECK(yyjson_get_int(yyjson_obj_get(video, "height")) == 360);
        CHECK(yyjson_equals_str(yyjson_obj_get(audio, "codec_type"), "audio"));
        CHECK(yyjson_equals_str(yyjson_obj_get(audio, "codec_name"), "aac"));
        yyjson_doc_free(doc);

        /* Attached cover art as stream 0 must not replace the real video stream. */
        char cover[512], vid_cover[512];
        snprintf(cover, sizeof(cover), "%s/cover.jpg", root);
        snprintf(vid_cover, sizeof(vid_cover), "%s/with-cover.mp4", root);
        char *gen_cover[] = {"ffmpeg", "-y", "-v", "error", "-nostdin", "-f", "lavfi", "-i",
                             "color=c=red:size=160x120", "-frames:v", "1", cover, NULL};
        CHECK(owe_spawn_capture("ffmpeg", gen_cover, log, sizeof(log), 15000) == 0);
        char *mux_cover[] = {"ffmpeg", "-y", "-v", "error", "-nostdin",
                             "-i", cover, "-i", vid_large,
                             "-map", "0:v:0", "-map", "1:v:0",
                             "-c", "copy", "-disposition:v:0", "attached_pic",
                             vid_cover, NULL};
        CHECK(owe_spawn_capture("ffmpeg", mux_cover, log, sizeof(log), 15000) == 0);
        CHECK(owed_transcode_video(vid_cover, 18, 640, 360, cached_960, sizeof(cached_960)) ==
              OWED_VIDEO_TRANSCODED);
        char *probe_c[] = {"ffprobe", "-v", "error", "-show_entries",
                           "stream=width,height,nb_frames", "-of", "json", cached_960, NULL};
        CHECK(owe_spawn_capture("ffprobe", probe_c, log, sizeof(log), 5000) == 0);
        doc = yyjson_read(log, strlen(log), 0);
        CHECK(doc);
        streams = yyjson_obj_get(yyjson_doc_get_root(doc), "streams");
        CHECK(yyjson_arr_size(streams) == 1);
        video = yyjson_arr_get(streams, 0);
        CHECK(yyjson_get_int(yyjson_obj_get(video, "width")) == 640);
        CHECK(yyjson_get_int(yyjson_obj_get(video, "height")) == 428);
        CHECK(atoi(yyjson_get_str(yyjson_obj_get(video, "nb_frames"))) > 1);
        yyjson_doc_free(doc);
        puts("Real video downscale passed");
    }
    {
        char cache[512];
        char big[1024];
        char small[1024];
        struct timespec times[2];
        int big_fd;
        int small_fd;
        CHECK(owe_transcode_cache_dir(cache, sizeof(cache)) == 0);
        CHECK(owe_mkdir_p(cache) == 0);
        snprintf(big, sizeof(big), "%s/prune-big.mp4", cache);
        snprintf(small, sizeof(small), "%s/prune-small.mp4", cache);
        big_fd = open(big, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        small_fd = open(small, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        CHECK(big_fd >= 0 && small_fd >= 0);
        CHECK(ftruncate(big_fd, 2 * 1024 * 1024) == 0);
        CHECK(ftruncate(small_fd, 4096) == 0);
        close(big_fd);
        close(small_fd);
        times[0].tv_sec = time(NULL) - 3600;
        times[0].tv_nsec = 0;
        times[1] = times[0];
        CHECK(utimensat(AT_FDCWD, big, times, 0) == 0);
        owed_transcode_set_cache_limit(1);
        owed_transcode_prune_cache();
        CHECK(!owed_transcode_file_ready(big));
        CHECK(owed_transcode_file_ready(small));
        unlink(small);
        puts("Cache eviction passed");
    }
    char *remove[] = {"rm", "-rf", "--", root, NULL};
    CHECK(owe_spawn_capture("rm", remove, log, sizeof(log), 2000) == 0);
    puts("Real GIF and poster conversion passed");
    return 0;
}
