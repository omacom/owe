#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "config.h"
#include "shell.h"
#include "strutil.h"
#include "xdg.h"

static int failures = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);                                    \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

static void test_kind(void) {
    CHECK(owe_kind_from_path("a.mp4") == OWE_KIND_VIDEO, "mp4 is video");
    CHECK(owe_kind_from_path("A.MP4") == OWE_KIND_VIDEO, "MP4 is video");
    CHECK(owe_kind_from_path("a.webm") == OWE_KIND_VIDEO, "webm is video");
    CHECK(owe_kind_from_path("a.mkv") == OWE_KIND_VIDEO, "mkv is video");
    CHECK(owe_kind_from_path("a.mov") == OWE_KIND_VIDEO, "mov is video");
    CHECK(owe_kind_from_path("a.avi") == OWE_KIND_VIDEO, "avi is video");
    CHECK(owe_kind_from_path("a.m4v") == OWE_KIND_VIDEO, "m4v is video");
    CHECK(owe_kind_from_path("a.mpeg") == OWE_KIND_VIDEO, "mpeg is video");
    CHECK(owe_kind_from_path("a.mpg") == OWE_KIND_VIDEO, "mpg is video");
    CHECK(owe_kind_from_path("a.ts") == OWE_KIND_VIDEO, "ts is video");
    CHECK(owe_kind_from_path("a.m2ts") == OWE_KIND_VIDEO, "m2ts is video");
    CHECK(owe_kind_from_path("a.mts") == OWE_KIND_VIDEO, "mts is video");
    CHECK(owe_kind_from_path("a.wmv") == OWE_KIND_VIDEO, "wmv is video");
    CHECK(owe_kind_from_path("a.asf") == OWE_KIND_VIDEO, "asf is video");
    CHECK(owe_kind_from_path("a.flv") == OWE_KIND_VIDEO, "flv is video");
    CHECK(owe_kind_from_path("a.f4v") == OWE_KIND_VIDEO, "f4v is video");
    CHECK(owe_kind_from_path("a.ogv") == OWE_KIND_VIDEO, "ogv is video");
    CHECK(owe_kind_from_path("a.3gp") == OWE_KIND_VIDEO, "3gp is video");
    CHECK(owe_kind_from_path("a.3g2") == OWE_KIND_VIDEO, "3g2 is video");
    CHECK(owe_kind_from_path("a.apng") == OWE_KIND_VIDEO, "apng is video");
    CHECK(owe_kind_from_path("a.TS") == OWE_KIND_VIDEO, "TS is video");
    CHECK(owe_kind_from_path("a.gif") == OWE_KIND_GIF, "gif is gif");
    CHECK(owe_kind_from_path("a.GIF") == OWE_KIND_GIF, "GIF is gif");
    CHECK(owe_kind_from_path("a.png") == OWE_KIND_STILL, "png is still");
    CHECK(owe_kind_from_path("a.jpg") == OWE_KIND_STILL, "jpg is still");
    CHECK(owe_kind_from_path("a.webp") == OWE_KIND_STILL, "webp is still");
    CHECK(owe_kind_from_path("a.avif") == OWE_KIND_STILL, "avif is still");
    CHECK(owe_kind_from_path("a.txt") == OWE_KIND_UNKNOWN, "txt is unknown");
    CHECK(owe_kind_from_path("") == OWE_KIND_UNKNOWN, "empty is unknown");
    CHECK(owe_kind_from_path(NULL) == OWE_KIND_UNKNOWN, "null is unknown");
    CHECK(strcmp(owe_kind_to_string(OWE_KIND_VIDEO), "video") == 0, "kind video string");
    CHECK(strcmp(owe_kind_to_string(OWE_KIND_GIF), "gif") == 0, "kind gif string");
    CHECK(strcmp(owe_kind_to_string(OWE_KIND_STILL), "still") == 0, "kind still string");
}

static void test_trim(void) {
    char a[] = "  hello  ";
    char b[] = "x";
    char c[] = "   ";
    owe_trim(a);
    owe_trim(b);
    owe_trim(c);
    CHECK(strcmp(a, "hello") == 0, "trim spaces");
    CHECK(strcmp(b, "x") == 0, "trim single");
    CHECK(strcmp(c, "") == 0, "trim all");
}

static void test_config_defaults(void) {
    owe_config_t cfg;
    owe_config_defaults(&cfg);
    CHECK(cfg.pause_fullscreen, "default pause fullscreen");
    CHECK(!cfg.pause_occupied_workspace, "default do not pause occupied");
    CHECK(!cfg.battery_poster, "default no battery poster");
    CHECK(strcmp(cfg.battery_mode, "play") == 0, "default battery mode");
    CHECK(strcmp(cfg.loops_mode, "auto") == 0, "default loops mode");
    CHECK(cfg.gif_fps == 20, "default gif fps");
    CHECK(cfg.gif_crf == 20, "default gif crf");
    CHECK(cfg.cache_max_mb == 512, "default cache budget");
    CHECK(cfg.fade_ms == 250, "default fade");
}

static void test_config_multiline(void) {
    char path[] = "/tmp/owe-config-multiline-XXXXXX";
    int fd = mkstemp(path);
    owe_config_t cfg;
    FILE *f;
    CHECK(fd >= 0, "mkstemp");
    f = fdopen(fd, "w");
    fprintf(f, "[pause]\nblocklist = [\n  \"obs\",\n  'steam',\n]\n"
               "[transcode]\ncache_max_mb = 128\n"
               "[unknown]\nkey = 1\n");
    fclose(f);
    owe_config_defaults(&cfg);
    CHECK(owe_config_load(&cfg, path) == 0, "multiline config loads");
    CHECK(cfg.blocklist_count == 2, "multiline blocklist count");
    CHECK(strcmp(cfg.blocklist[0], "obs") == 0, "multiline blocklist 0");
    CHECK(strcmp(cfg.blocklist[1], "steam") == 0, "multiline blocklist 1");
    CHECK(cfg.cache_max_mb == 128, "cache budget parsed");
    unlink(path);
}

static void test_config_load(void) {
    char path[] = "/tmp/owe-config-test-XXXXXX";
    int fd = mkstemp(path);
    owe_config_t cfg;
    FILE *f;
    CHECK(fd >= 0, "mkstemp");
    f = fdopen(fd, "w");
    fprintf(f, "# comment\n[pause]\nfullscreen = false\noccupied_workspace = no\n"
               "battery_poster = false\nbattery_mode = \"pause\"\n"
               "blocklist = [obs, steam]\n[loops]\nmode = \"on\"\n[transcode]\ngif_fps = 15\ngif_crf = 23\n"
               "[render]\nfade_ms = 100\n");
    fclose(f);
    owe_config_defaults(&cfg);
    CHECK(owe_config_load(&cfg, path) == 0, "config load");
    CHECK(!cfg.pause_fullscreen, "parse fullscreen false");
    CHECK(!cfg.pause_occupied_workspace, "parse occupied false");
    CHECK(!cfg.battery_poster, "parse battery poster false");
    CHECK(strcmp(cfg.battery_mode, "pause") == 0, "parse battery mode");
    CHECK(strcmp(cfg.loops_mode, "on") == 0, "parse loops mode");
    CHECK(cfg.gif_fps == 15, "parse gif fps");
    CHECK(cfg.gif_crf == 23, "parse gif crf");
    CHECK(cfg.fade_ms == 100, "parse fade");
    CHECK(cfg.blocklist_count == 2, "parse blocklist count");
    CHECK(strcmp(cfg.blocklist[0], "obs") == 0, "parse blocklist 0");
    CHECK(strcmp(cfg.blocklist[1], "steam") == 0, "parse blocklist 1");
    unlink(path);
}

static void test_loops_mode(void) {
    char path[] = "/tmp/owe-loops-mode-XXXXXX";
    int fd = mkstemp(path);
    owe_config_t cfg;
    FILE *f;
    CHECK(fd >= 0, "mkstemp loops mode");
    owe_config_defaults(&cfg);
    CHECK(owe_loops_should_play(&cfg, false, false), "auto plays on AC");
    CHECK(!owe_loops_should_play(&cfg, false, true), "auto pauses on battery");
    CHECK(!owe_loops_should_play(&cfg, true, false), "auto respects animations off");

    f = fdopen(fd, "w");
    fprintf(f, "[loops]\nmode = \"on\"\n");
    fclose(f);
    CHECK(owe_config_load(&cfg, path) == 0, "loops mode on loads");
    CHECK(owe_loops_should_play(&cfg, false, false), "on plays on AC");
    CHECK(owe_loops_should_play(&cfg, false, true), "on plays on battery");
    CHECK(!owe_loops_should_play(&cfg, true, true), "on respects animations off");

    f = fopen(path, "w");
    fprintf(f, "[loops]\nmode = \"off\"\n");
    fclose(f);
    CHECK(owe_config_load(&cfg, path) == 0, "loops mode off loads");
    CHECK(!owe_loops_should_play(&cfg, false, false), "off stays on still on AC");
    CHECK(!owe_loops_should_play(&cfg, false, true), "off stays on still on battery");

    f = fopen(path, "w");
    fprintf(f, "[loops]\nmode = \"bogus\"\n");
    fclose(f);
    CHECK(owe_config_load(&cfg, path) != 0, "invalid loops mode fails");
    CHECK(strcmp(cfg.loops_mode, "off") == 0, "failed reload preserves loops mode");
    unlink(path);
}

static void test_theme_loop_for(void) {
    char dir[] = "/tmp/owe-loop-test-XXXXXX", path[512], loop[512];
    FILE *f;
    CHECK(mkdtemp(dir) != NULL, "mkdtemp");
    snprintf(path, sizeof(path), "%s/loops", dir);
    mkdir(path, 0700);
    snprintf(path, sizeof(path), "%s/loops/road.mp4", dir);
    f = fopen(path, "w");
    fclose(f);
    snprintf(path, sizeof(path), "%s/road.webp", dir);
    CHECK(owe_theme_loop_for(path, loop, sizeof(loop)) == 0, "a still finds its loop");
    snprintf(path, sizeof(path), "%s/loops/road.mp4", dir);
    CHECK(strcmp(loop, path) == 0, "the loop is loops/<stem>.mp4 beside the still");
    snprintf(path, sizeof(path), "%s/sky.webp", dir);
    CHECK(owe_theme_loop_for(path, loop, sizeof(loop)) != 0, "a still without a loop finds none");
    snprintf(path, sizeof(path), "%s/loops/road.mp4", dir);
    unlink(path);
    snprintf(path, sizeof(path), "%s/loops", dir);
    rmdir(path);
    rmdir(dir);
}

static void test_shell_reply_accepted(void) {
    CHECK(owed_shell_reply_accepted("ok"), "ok is accepted");
    CHECK(owed_shell_reply_accepted("ok\n"), "ok with newline is accepted");
    CHECK(owed_shell_reply_accepted(" ok \r\n"), "ok with whitespace is accepted");
    CHECK(owed_shell_reply_accepted(""), "empty reply is accepted");
    CHECK(owed_shell_reply_accepted(NULL), "null reply is accepted");
    CHECK(!owed_shell_reply_accepted("unknown"), "unknown is rejected");
    CHECK(!owed_shell_reply_accepted("unknown\n"), "unknown with newline is rejected");
    CHECK(!owed_shell_reply_accepted("error"), "error is rejected");
}

static void test_shell_plugin_list_state(void) {
    CHECK(owed_shell_plugin_list_state(
              "[{\"id\":\"omarchy.bar\",\"enabled\":true,\"active\":true},"
              "{\"id\":\"omarchy.background\",\"enabled\":true,\"active\":false}]") ==
              OWE_SHELL_PLUGIN_ENABLED,
          "enabled background plugin ignores false active field");
    CHECK(owed_shell_plugin_list_state(
              "[{\"id\":\"omarchy.background\",\"enabled\":false,\"active\":true}]") ==
              OWE_SHELL_PLUGIN_DISABLED,
          "disabled background plugin ignores true active field");
    CHECK(owed_shell_plugin_list_state(
              "[{\"id\":\"omarchy.background\",\"enabled\":false,\"active\":false}]") ==
              OWE_SHELL_PLUGIN_DISABLED,
          "disabled background plugin is reported disabled");
    CHECK(owed_shell_plugin_list_state(
              "[{\"id\":\"omarchy.background\",\"enabled\":true}]") ==
              OWE_SHELL_PLUGIN_ENABLED,
          "enabled background plugin without active field is enabled");
    CHECK(owed_shell_plugin_list_state("[]") == OWE_SHELL_PLUGIN_DISABLED,
          "empty plugin list reports disabled");
    CHECK(owed_shell_plugin_list_state("[{\"id\":\"omarchy.bar\",\"enabled\":true}]") ==
              OWE_SHELL_PLUGIN_DISABLED,
          "missing background plugin reports disabled");
    CHECK(owed_shell_plugin_list_state("") == OWE_SHELL_PLUGIN_UNKNOWN,
          "empty output is unknown");
    CHECK(owed_shell_plugin_list_state(NULL) == OWE_SHELL_PLUGIN_UNKNOWN,
          "null output is unknown");
    CHECK(owed_shell_plugin_list_state("not json") == OWE_SHELL_PLUGIN_UNKNOWN,
          "non-json output is unknown");
    CHECK(owed_shell_plugin_list_state("{\"enabled\":true}") == OWE_SHELL_PLUGIN_UNKNOWN,
          "non-array json is unknown");
}

int main(void) {
    test_kind();
    test_trim();
    test_config_defaults();
    test_config_load();
    test_config_multiline();
    test_loops_mode();
    test_theme_loop_for();
    test_shell_reply_accepted();
    test_shell_plugin_list_state();
    if (failures == 0) {
        printf("all unit tests passed\n");
        return 0;
    }
    printf("%d failures\n", failures);
    return 1;
}
