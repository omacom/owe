#include "../src/render/render_ipc.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

struct owe_mpv { bool hdr; bool muted; bool stopped; bool paused; int resumes; };
struct owe_still { int result; };
struct owe_feed { bool active; bool has_clients; };
static owe_app_t app;
static int render_requests;
static bool still_busy = true;
static int reload_width;
static int reload_height;
static bool cancelled;

owe_app_t *owe_app_get(void) { return &app; }
void owe_app_request_render(void) { render_requests++; }
void owe_feed_start(struct owe_feed *feed) { feed->active = true; }
void owe_feed_stop(struct owe_feed *feed) { feed->active = false; }
bool owe_feed_has_clients(struct owe_feed *feed) { return feed && feed->has_clients; }
void owe_mpv_set_muted(struct owe_mpv *mpv, bool muted) { mpv->muted = muted; }
void owe_mpv_set_paused(struct owe_mpv *mpv, bool paused) {
    mpv->paused = paused;
    if (!paused) mpv->resumes++;
}
bool owe_mpv_set_hdr(struct owe_mpv *mpv, bool allowed, unsigned peak) {
    (void)peak;
    return mpv->hdr = allowed;
}
void owe_mpv_stop(struct owe_mpv *mpv) { mpv->stopped = true; }
void owe_still_unload(struct owe_still *still) { (void)still; }
void owe_still_cancel(struct owe_still *still) { cancelled = true; still->result = 0; }
bool owe_still_busy(struct owe_still *still) { (void)still; return still_busy; }
int owe_still_poll(struct owe_still *still) { return still->result; }
bool owe_still_has_image(struct owe_still *still) { (void)still; return true; }
const char *owe_still_path(struct owe_still *still) { (void)still; return "/still.png"; }
int owe_still_decoded_max(struct owe_still *still, int *w, int *h) {
    (void)still; *w = 1280; *h = 720; return 0;
}
void owe_wayland_outputs_max_size(struct owe_wayland *wl, int *w, int *h) {
    (void)wl; *w = 3840; *h = 2160;
}
int owe_still_start(struct owe_still *still, const char *path, int w, int h) {
    (void)still; (void)path; reload_width = w; reload_height = h; return 0;
}

static void test_snapshot_size(void) {
    int w = 0, h = 0;

    /* Mixed-orientation 3840x2160 + 2160x3840 outputs yield square 3840x3840 max bounds.
     * A 2560x1708 video fits natively without upscaling or square cropping. */
    owe_snapshot_size(2560, 1708, 3840, 3840, &w, &h);
    CHECK(w == 2560 && h == 1708);

    /* Cover-crop sizing keeps native dimensions when either axis is <= max bounds,
     * and downscales proportionally only when both axes exceed the bounds. */
    owe_snapshot_size(3840, 2160, 2560, 2560, &w, &h);
    CHECK(w == 3840 && h == 2160);
    owe_snapshot_size(2160, 3840, 2560, 2560, &w, &h);
    CHECK(w == 2160 && h == 3840);
    owe_snapshot_size(7680, 4320, 2560, 2560, &w, &h);
    CHECK(w == 4551 && h == 2560);
    owe_snapshot_size(4320, 7680, 2560, 2560, &w, &h);
    CHECK(w == 2560 && h == 4551);

    /* Single-output bounds downscale for cover crop without losing cover resolution. */
    owe_snapshot_size(5120, 1440, 1920, 1080, &w, &h);
    CHECK(w == 3840 && h == 1080);
    owe_snapshot_size(3840, 2160, 1920, 1080, &w, &h);
    CHECK(w == 1920 && h == 1080);
    owe_snapshot_size(1080, 1920, 1920, 1080, &w, &h);
    CHECK(w == 1080 && h == 1920);
    owe_snapshot_size(2160, 3840, 1920, 1080, &w, &h);
    CHECK(w == 1920 && h == 3413);

    /* Single-output matching aspect ratio stays unchanged and never upscales. */
    owe_snapshot_size(1920, 1080, 1920, 1080, &w, &h);
    CHECK(w == 1920 && h == 1080);
    owe_snapshot_size(1280, 720, 1920, 1080, &w, &h);
    CHECK(w == 1280 && h == 720);

    /* Unknown video dimensions fall back to the output bounds. */
    owe_snapshot_size(0, 0, 3840, 2160, &w, &h);
    CHECK(w == 3840 && h == 2160);
    owe_snapshot_size(0, 1080, 1920, 1080, &w, &h);
    CHECK(w == 1920 && h == 1080);
    owe_snapshot_size(1920, 0, 1920, 1080, &w, &h);
    CHECK(w == 1920 && h == 1080);
    owe_snapshot_size(-1, 1080, 1920, 1080, &w, &h);
    CHECK(w == 1920 && h == 1080);

    /* Invalid output bounds pass through so callers reject them cleanly. */
    owe_snapshot_size(2560, 1708, 0, 0, &w, &h);
    CHECK(w == 0 && h == 0);
    owe_snapshot_size(2560, 1708, 1920, 0, &w, &h);
    CHECK(w == 1920 && h == 0);

    /* Null output pointers are ignored cleanly. */
    w = 0;
    h = 0;
    owe_snapshot_size(2560, 1708, 3840, 3840, &w, NULL);
    owe_snapshot_size(2560, 1708, 3840, 3840, NULL, &h);
    CHECK(w == 2560 && h == 1708);
}

int main(void) {
    test_snapshot_size();
    puts("snapshot sizing preserves video aspect ratio");
    struct owe_mpv mpv = {.muted = true};
    struct owe_still still = {0};
    struct owe_feed feed = {.active = true};
    struct owe_render_ipc ipc = {.pending_client = -1};
    app.mpv = &mpv;
    app.still = &still;
    app.feed = &feed;
    app.feeding = true;
    strcpy(ipc.pending_path, "/still.png");

    owe_render_ipc_poll_still(&ipc);
    CHECK(app.feeding && feed.active && mpv.muted && !mpv.stopped && render_requests == 0);
    still.result = -1;
    owe_render_ipc_poll_still(&ipc);
    CHECK(app.feeding && feed.active && mpv.muted && !mpv.stopped && render_requests == 0);
    still.result = 1;
    strcpy(ipc.pending_path, "/still.png");
    owe_render_ipc_poll_still(&ipc);
    CHECK(!app.feeding && !feed.active && !mpv.muted && mpv.stopped && render_requests == 1);
    CHECK(strcmp(app.current_path, "/still.png") == 0 && strcmp(app.current_kind, "still") == 0);
    stop_feed(&app);
    CHECK(render_requests == 1);
    puts("renderer feed-to-still transition checks passed");

    /* The lock screen takes sRGB, also while the video plays in HDR. */
    mpv.hdr = true;
    start_feed(&app);
    CHECK(app.feeding && !mpv.hdr);
    puts("renderer HDR to feed transition checks passed");

    /* No feed clients can pause mpv without a desktop pause request. */
    app.feeding = feed.active = true;
    mpv.paused = true;
    stop_feed(&app);
    CHECK(!mpv.paused && !app.feeding && !feed.active);
    app.feeding = feed.active = true;
    app.paused = true;
    stop_feed(&app);
    CHECK(mpv.paused);

    /* Starting a feed with no clients and pausing or stopping an active feed
     * must not spuriously resume mpv. */
    mpv.paused = true;
    mpv.resumes = 0;
    feed.has_clients = false;
    start_feed(&app);
    CHECK(app.feeding && feed.active && mpv.paused && mpv.resumes == 0);
    pause_playback(&app);
    CHECK(!app.feeding && !feed.active && app.paused && mpv.paused && mpv.resumes == 0);
    feed.has_clients = true;
    start_feed(&app);
    CHECK(app.feeding && !mpv.paused && mpv.resumes == 1);
    mpv.paused = true;
    stop_feed_only(&app);
    CHECK(!app.feeding && !feed.active && mpv.resumes == 1);
    app.paused = false;

    /* Expired asynchronous loads cannot replace the previous image. */
    still.result = 1;
    strcpy(ipc.pending_path, "/late.png");
    ipc.pending_deadline_ms = owe_ipc_now_ms() - 1;
    owe_render_ipc_poll_still(&ipc);
    CHECK(cancelled && !*ipc.pending_path && *ipc.load_error);
    CHECK(strcmp(app.current_path, "/still.png") == 0);

    /* A late decode reply belongs to the original connection only. */
    int first[2], replacement[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, first) == 0);
    ipc.clients[0].fd = -1;
    owe_ipc_client_open(&ipc.clients[0], first[0]);
    ipc.pending_client = 0;
    ipc.pending_generation = ipc.clients[0].generation;
    client_remove(&ipc, 0);
    close(first[1]);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, replacement) == 0);
    owe_ipc_client_open(&ipc.clients[0], replacement[0]);
    pending_reply(&ipc, 1, NULL);
    char reply[64];
    CHECK(recv(replacement[1], reply, sizeof(reply), MSG_DONTWAIT) < 0 && errno == EAGAIN);
    ipc.pending_client = 0;
    ipc.pending_generation = ipc.clients[0].generation;
    pending_reply(&ipc, 1, NULL);
    CHECK(recv(replacement[1], reply, sizeof(reply), 0) > 0);
    client_remove(&ipc, 0);
    close(replacement[1]);
    puts("still replies follow connection generations");
    CHECK(!owe_render_ipc_reload_still(&ipc));
    CHECK(reload_width == 0);
    still_busy = false;
    CHECK(owe_render_ipc_reload_still(&ipc));
    CHECK(reload_width == 3840 && reload_height == 2160);
    puts("output growth retries after the current still decode");
    return 0;
}
