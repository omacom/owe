#include <fcntl.h>
#include <stdbool.h>
#include <epoxy/gl.h>
#include <EGL/egl.h>

static bool fail_next_swap;
static EGLBoolean test_swap_buffers(EGLDisplay display, EGLSurface surface) {
    if (fail_next_swap) {
        fail_next_swap = false;
        return eglSwapBuffers(display, EGL_NO_SURFACE);
    }
    return eglSwapBuffers(display, surface);
}

#define eglSwapBuffers test_swap_buffers
#include "../src/render/egl.c"
#undef eglSwapBuffers
#include "../src/render/wayland.c"

/* Count the GL fences that mpv holds. */
static int live_fences;
static PFNGLFENCESYNCPROC real_fence_sync;
static PFNGLDELETESYNCPROC real_delete_sync;
static GLsync test_fence_sync(GLenum condition, GLbitfield flags) {
    GLsync sync = real_fence_sync(condition, flags);
    if (sync) live_fences++;
    return sync;
}
static void test_delete_sync(GLsync sync) {
    if (sync) live_fences--;
    real_delete_sync(sync);
}
static __eglMustCastToProperFunctionPointerType test_get_proc_address(const char *name) {
    __eglMustCastToProperFunctionPointerType fn = eglGetProcAddress(name);
    if (!strcmp(name, "glFenceSync")) {
        real_fence_sync = (PFNGLFENCESYNCPROC)fn;
        return (__eglMustCastToProperFunctionPointerType)test_fence_sync;
    }
    if (!strcmp(name, "glDeleteSync")) {
        real_delete_sync = (PFNGLDELETESYNCPROC)fn;
        return (__eglMustCastToProperFunctionPointerType)test_delete_sync;
    }
    return fn;
}

#define eglGetProcAddress test_get_proc_address
#include "../src/render/mpv.c"
#undef eglGetProcAddress
#include "render_ipc.h"
#include "common_ipc.h"
#include "owe_spawn.h"
#include "yyjson.h"

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static owe_app_t app;
static struct owe_wayland wl;
static owe_output_t outputs[2];
static int peer;
static int failures;
static int client;
static char root[] = "/tmp/owe-transition-XXXXXX";
static unsigned char samples[2][4];
static int blended[2];
static int dark_frames[2];
static int total_frames;
static bool capture;
static int capture_stage;
static bool callbacks_enabled = true;
static bool poll_transition = true;
static bool poll_still = true;

owe_app_t *owe_app_get(void) { return &app; }
void owe_app_request_render(void) { owe_wayland_request_render(&wl); }
void owe_app_on_outputs_changed(void) {}

/* The renderer uses real EGL buffers, libmpv, image decode, and the Wayland draw loop.
 * Only compositor frame callbacks come from the test clock. */
static int init_display(void) {
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL)) return 77;
    CHECK(eglBindAPI(EGL_OPENGL_API));
    EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
                     EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLConfig config;
    EGLint count;
    CHECK(eglChooseConfig(display, attrs, &config, 1, &count) && count == 1);
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, NULL);
    CHECK(context != EGL_NO_CONTEXT);
    app.egl = calloc(1, sizeof(*app.egl));
    CHECK(app.egl);
    *app.egl = (struct owe_egl){.display = display, .context = context, .config = config};
    wl.egl = app.egl;
    wl.outputs = outputs;
    wl.output_count = 2;
    app.wl = &wl;
    for (int i = 0; i < 2; i++) {
        owe_output_t *out = &outputs[i];
        out->width = i ? 96 : 128;
        out->height = 72;
        out->buffer_w = out->width;
        out->buffer_h = out->height;
        out->scale = 1;
        out->configured = out->frame_ready = out->frame_pending = 1;
        out->owner = &wl;
        snprintf(out->name, sizeof(out->name), "OWE-TEST-%d", i);
        EGLint size[] = {EGL_WIDTH, out->width, EGL_HEIGHT, out->height, EGL_NONE};
        out->egl_surface = eglCreatePbufferSurface(display, config, size);
        CHECK(out->egl_surface != EGL_NO_SURFACE);
        CHECK(owe_egl_prepare_output(app.egl, out) == 0);
    }
    outputs[0].next = &outputs[1];
    app.mpv = owe_mpv_new(&wl);
    CHECK(app.mpv);
    printf("OpenGL renderer: %s\n", glGetString(GL_RENDERER));
    int sockets[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    peer = sockets[1];
    wl.display = wl_display_connect_to_fd(sockets[0]);
    CHECK(wl.display);
    for (int i = 0; i < 2; i++) {
        outputs[i].surface = (struct wl_surface *)wl_proxy_create((struct wl_proxy *)wl.display, &wl_surface_interface);
        CHECK(outputs[i].surface);
    }
    app.still = owe_still_new(&wl, app.egl);
    app.transition = owe_still_new(&wl, app.egl);
    CHECK(app.still && app.transition);
    char socket_path[256];
    snprintf(socket_path, sizeof(socket_path), "%s/render.sock", root);
    app.ipc = owe_render_ipc_new(socket_path);
    CHECK(app.ipc);
    client = owe_ipc_connect(socket_path);
    CHECK(client >= 0);
    owe_render_ipc_accept(app.ipc);
    return 0;
}

static void tick(void) {
    owe_render_ipc_poll_clients(app.ipc);
    if (poll_still) owe_render_ipc_poll_still(app.ipc);
    if (poll_transition && owe_still_busy(app.transition)) {
        owe_still_poll(app.transition);
        owe_app_request_render();
    }
    if (owe_mpv_process_updates(app.mpv)) {
        if (app.preparing && !owe_mpv_ready(app.mpv)) {
            if (owe_mpv_prepare_frame(app.mpv, 128, 72) == 0) owe_mpv_report_swap(app.mpv);
        } else owe_app_request_render();
    }
    for (int i = 0; i < 2; i++) {
        if (callbacks_enabled && outputs[i].frame_callback) frame_done(&outputs[i], outputs[i].frame_callback, 0);
    }
    owe_wayland_render_pending(&wl);
    for (int i = 0; i < 2; i++) {
        if (!outputs[i].egl_surface) continue;
        CHECK(owe_egl_prepare_output(app.egl, &outputs[i]) == 0);
        glReadPixels(outputs[i].width / 2, outputs[i].height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, samples[i]);
        CHECK(glGetError() == GL_NO_ERROR);
        if (samples[i][0] > 20 && samples[i][2] > 20 && samples[i][1] < 15) blended[i]++;
        if (samples[i][0] + samples[i][2] < 220) dark_frames[i]++;
        const char *directory = getenv("OWE_TRANSITION_CAPTURE_DIR");
        if (i == 0 && capture && directory && capture_stage < 3 &&
            ((capture_stage == 0 && samples[i][0] > 240 && samples[i][2] < 10) ||
             (capture_stage == 1 && samples[i][0] > 110 && samples[i][0] < 145 && samples[i][2] > 110) ||
             (capture_stage == 2 && samples[i][0] < 10 && samples[i][2] > 240))) {
            unsigned char pixels[128 * 72 * 3];
            glReadPixels(0, 0, 128, 72, GL_RGB, GL_UNSIGNED_BYTE, pixels);
            char path[4096];
            snprintf(path, sizeof(path), "%s/frame-%d.ppm", directory, capture_stage++);
            FILE *file = fopen(path, "wb");
            CHECK(file);
            fprintf(file, "P6\n128 72\n255\n");
            CHECK(fwrite(pixels, 1, sizeof(pixels), file) == sizeof(pixels));
            CHECK(fclose(file) == 0);
            printf("Captured RGB %u,%u,%u to %s\n", samples[i][0], samples[i][1], samples[i][2], path);
        }
    }
    total_frames++;
    usleep(16000);
}

static void run_ms(int ms) {
    int64_t end = now_ms() + ms;
    do { tick(); } while (now_ms() < end);
}

static void await_video(void) {
    int64_t deadline = now_ms() + 5000;
    while (!owe_mpv_ready(app.mpv) && now_ms() < deadline) tick();
}

/* Wait for a state, never for a fixed slice of wall clock. Software decode
   under sanitizers runs behind real time, so a window sized to the media
   duration fails on slow machines while the behaviour under test is correct.
   The deadlines below only bound a hang; a real regression still fails. */
static void await_eof(void) {
    int64_t deadline = now_ms() + 10000;
    while (!owe_mpv_eof(app.mpv) && now_ms() < deadline) tick();
}

static void await_position(double target) {
    int64_t deadline = now_ms() + 5000;
    while (owe_mpv_time_pos(app.mpv) <= target && now_ms() < deadline) tick();
}

static void command(const char *line) {
    CHECK(owe_ipc_send_line(client, line) == 0);
    struct pollfd pfd = {.fd = client, .events = POLLIN};
    int64_t deadline = now_ms() + 5000;
    while (poll(&pfd, 1, 0) == 0 && now_ms() < deadline) tick();
    char reply[8192];
    CHECK(owe_ipc_recv_line(client, reply, sizeof(reply)) == 0);
    if (!strstr(reply, "\"status\":\"ok\"")) fprintf(stderr, "command %s: %s\n", line, reply);
    CHECK(strstr(reply, "\"status\":\"ok\""));
}

static void still(void) {
    char line[1024];
    command("{\"cmd\":\"fade\",\"ms\":0}");
    snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s/red.png\",\"kind\":\"still\"}", root);
    command(line);
    /* Let the outgoing still settle before the next fade setting takes effect. */
    run_ms(300);
    CHECK(samples[0][0] > 240 && samples[0][2] < 10);
    CHECK(samples[1][0] > 240 && samples[1][2] < 10);
}

static void video(int fade) {
    char line[1024];
    snprintf(line, sizeof(line), "{\"cmd\":\"fade\",\"ms\":%d}", fade);
    command(line);
    memset(blended, 0, sizeof(blended));
    memset(dark_frames, 0, sizeof(dark_frames));
    total_frames = 0;
    snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s/blue.mp4\",\"kind\":\"video\",\"from\":\"%s/red.png\"}", root, root);
    command(line);
}

static void verify(bool condition, const char *description) {
    printf("%s: %s\n", condition ? "PASS" : "FAIL", description);
    /* A hung test is killed with this output still buffered. */
    fflush(stdout);
    if (!condition) failures++;
}

static void verify_mixed_snapshot(int expected_w, int expected_h, const char *description) {
    char path[256], line[1024], magic[3];
    int w, h, max;
    int saved_w = outputs[1].buffer_w, saved_h = outputs[1].buffer_h;
    snprintf(path, sizeof(path), "%s/mixed.ppm", root);
    snprintf(line, sizeof(line), "{\"cmd\":\"snapshot\",\"path\":\"%s\"}", path);

    /* Pair a portrait output with the landscape one to get square bounds. */
    outputs[1].buffer_w = 72;
    outputs[1].buffer_h = 128;
    command(line);
    outputs[1].buffer_w = saved_w;
    outputs[1].buffer_h = saved_h;

    FILE *file = fopen(path, "rb");
    CHECK(file && fscanf(file, "%2s %d %d %d", magic, &w, &h, &max) == 4);
    fclose(file);
    verify(strcmp(magic, "P6") == 0 && w == expected_w && h == expected_h && max == 255, description);
    unlink(path);
}

static void make_media(void) {
    char path[256], log[2048];
    snprintf(path, sizeof(path), "%s/red.png", root);
    char *png[] = {"ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=red:s=128x72",
                   "-frames:v", "1", "-threads", "1", path, NULL};
    CHECK(owe_spawn_capture("ffmpeg", png, log, sizeof(log), 10000) == 0);
    snprintf(path, sizeof(path), "%s/blue.mp4", root);
    char *mp4[] = {"ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=blue:s=128x72:r=30:d=3",
                   "-c:v", "libx264", "-threads", "1", "-pix_fmt", "yuv420p", path, NULL};
    CHECK(owe_spawn_capture("ffmpeg", mp4, log, sizeof(log), 10000) == 0);
}

int main(void) {
    verify(vaapi_interop_only("Intel", "Mesa Intel(R) Arc(tm) B390 (PTL)") &&
           vaapi_interop_only("AMD", "AMD Radeon 860M Graphics (radeonsi, krackan1, ACO)") &&
           vaapi_interop_only("X.Org", "AMD RENOIR (radeonsi, renoir, LLVM 15.0.7)") &&
           !vaapi_interop_only("NVIDIA Corporation", "NVIDIA GeForce RTX 4070 Ti/PCIe/SSE2") &&
           !vaapi_interop_only("Mesa", "llvmpipe (LLVM 21.1.8, 256 bits)") &&
           !vaapi_interop_only("Broadcom", "V3D 7.1.10.2") && !vaapi_interop_only(NULL, NULL),
           "only Intel and AMD GL limit mpv to the VA-API interop");
    verify(cuda_interop_only("NVIDIA Corporation") && !cuda_interop_only("nouveau") &&
           !cuda_interop_only("Intel") && !cuda_interop_only(NULL),
           "only proprietary NVIDIA GL selects the CUDA interop");
    verify(strcmp(default_hwdec("Intel", "Mesa Intel(R) UHD Graphics (ADL-S GT1)"), "vaapi,vaapi-copy") == 0 &&
           strcmp(default_hwdec("AMD", "AMD Radeon 860M Graphics (radeonsi, krackan1, ACO)"), "vaapi,vaapi-copy") == 0 &&
           strcmp(default_hwdec("NVIDIA Corporation", "NVIDIA GeForce RTX 4070 Ti/PCIe/SSE2"), "nvdec,nvdec-copy") == 0 &&
           strcmp(default_hwdec("Mesa", "llvmpipe (LLVM 21.1.8, 256 bits)"), "auto-safe") == 0 &&
           strcmp(default_hwdec("Mesa", "zink Vulkan 1.4(NVIDIA GeForce RTX 3060 (NVK GA106))"), "auto-safe") == 0 &&
           strcmp(default_hwdec("Mesa", "NV"), "auto-safe") == 0 &&
           strcmp(default_hwdec("Mesa", "NV1234"), "auto-safe") == 0 &&
           strcmp(default_hwdec(NULL, NULL), "auto-safe") == 0,
           "Intel/AMD use VA-API, NVIDIA uses NVDEC, other GPUs keep auto-safe");
    verify(strcmp(default_hwdec("nouveau", "NVE4"), "no") == 0 &&
           strcmp(default_hwdec("Mesa", "NVE7"), "no") == 0 &&
           strcmp(default_hwdec("Mesa", "NVE4"), "no") == 0 &&
           strcmp(default_hwdec("Mesa", "NV137"), "no") == 0 &&
           strcmp(default_hwdec("Mesa", "Gallium 0.4 on NVE7"), "no") == 0,
           "Nouveau GL decodes in software");
    verify(strcmp(default_hwdec_interop("Intel", "Mesa Intel(R) Arc(tm) B390 (PTL)", NULL), "vaapi") == 0 &&
           strcmp(default_hwdec_interop("NVIDIA Corporation", "NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2", NULL), "cuda") == 0 &&
           default_hwdec_interop("NVIDIA Corporation", "NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2", "vaapi") == NULL &&
           strcmp(default_hwdec_interop("NVIDIA Corporation", "NVIDIA GeForce RTX 2080 SUPER/PCIe/SSE2", "no"), "no") == 0 &&
           strcmp(default_hwdec_interop("nouveau", "NVE4", NULL), "no") == 0 &&
           strcmp(default_hwdec_interop("Mesa", "NVE7", NULL), "no") == 0 &&
           default_hwdec_interop("Broadcom", "V3D 7.1.10.2", NULL) == NULL,
           "hwdec interop matches the selected GPU and respects OWE_HWDEC overrides");
    setenv("LIBVA_DRIVER_NAME", "nvidia", 1);
    drop_nvidia_va_driver("NVIDIA Corporation", "NVIDIA GeForce RTX 4070 Ti/PCIe/SSE2");
    bool kept_on_nvidia = getenv("LIBVA_DRIVER_NAME") != NULL;
    drop_nvidia_va_driver("Intel", "Mesa Intel(R) UHD Graphics (ADL-S GT1)");
    bool dropped_on_intel = getenv("LIBVA_DRIVER_NAME") == NULL;
    setenv("LIBVA_DRIVER_NAME", "iHD", 1);
    drop_nvidia_va_driver("Intel", "Mesa Intel(R) UHD Graphics (ADL-S GT1)");
    bool kept_other_driver = getenv("LIBVA_DRIVER_NAME") != NULL;
    unsetenv("LIBVA_DRIVER_NAME");
    verify(kept_on_nvidia && dropped_on_intel && kept_other_driver,
           "Intel GL drops only LIBVA_DRIVER_NAME=nvidia");
    setenv("CUDA_DISABLE_PERF_BOOST", "1", 1);
    verify(cuda_perf_boost_disabled("NVIDIA Corporation", "nvdec,nvdec-copy") &&
           !cuda_perf_boost_disabled("NVIDIA Corporation", "no") &&
           !cuda_perf_boost_disabled("Intel", "nvdec,nvdec-copy") &&
           !cuda_perf_boost_disabled(NULL, "nvdec,nvdec-copy"),
           "the P2 opt-out is logged only when NVIDIA will create a CUDA context");
    setenv("CUDA_DISABLE_PERF_BOOST", "0", 1);
    bool user_keeps_boost = !cuda_perf_boost_disabled("NVIDIA Corporation", "nvdec,nvdec-copy");
    setenv("CUDA_DISABLE_PERF_BOOST", "", 1);
    bool empty_is_user_set = !cuda_perf_boost_disabled("NVIDIA Corporation", "nvdec,nvdec-copy");
    unsetenv("CUDA_DISABLE_PERF_BOOST");
    verify(user_keeps_boost && empty_is_user_set,
           "CUDA_DISABLE_PERF_BOOST=0 or an empty value is not the default opt-out");
    CHECK(mkdtemp(root));
    make_media();
    int rc = init_display();
    if (rc) return rc;
    char line[1024];
    snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s/blue.mp4\",\"kind\":\"video\"}", root);
    command(line);
    run_ms(350);
    verify(samples[0][2] > 240 && samples[0][0] < 10 &&
           samples[1][2] > 240 && samples[1][0] < 10,
           "a cold MP4 load displays video without a transition image");
    verify(samples[0][3] == 255 && samples[1][3] == 255 && outputs[0].opaque && outputs[1].opaque,
           "video frames are opaque and mark the surface opaque");
    {
        int fences = live_fences;
        uint64_t start = outputs[0].swaps + outputs[1].swaps;
        int64_t deadline = now_ms() + 5000;
        while (outputs[0].swaps + outputs[1].swaps < start + 20 && now_ms() < deadline) tick();
        verify(outputs[0].swaps + outputs[1].swaps >= start + 20 && live_fences == fences,
               "rendered video frames leave no GL fences behind");
    }

    uint64_t swaps = outputs[0].swaps;
    if (outputs[0].frame_callback) frame_done(&outputs[0], outputs[0].frame_callback, 0);
    owe_app_request_render();
    fail_next_swap = true;
    owe_wayland_render_pending(&wl);
    verify(!fail_next_swap && outputs[0].swap_failures == 1 && outputs[0].swaps == swaps &&
           outputs[0].frame_ready && outputs[0].frame_pending && !outputs[0].frame_callback,
           "a failed swap releases its undeliverable frame callback");
    owe_wayland_render_pending(&wl);
    verify(outputs[0].swaps == swaps + 1 && outputs[0].frame_callback,
           "the next frame retries after a failed swap");
    CHECK(owe_ipc_send_line(client, "{\"cmd\":\"status\"}") == 0);
    owe_render_ipc_poll_clients(app.ipc);
    char status[8192];
    CHECK(owe_ipc_recv_line(client, status, sizeof(status)) == 0);
    yyjson_doc *doc = yyjson_read(status, strlen(status), 0);
    CHECK(doc);
    yyjson_val *state = yyjson_doc_get_root(doc);
    CHECK(yyjson_get_uint(yyjson_obj_get(state, "swaps")) > 0);
    CHECK(yyjson_get_uint(yyjson_obj_get(state, "swap_failures")) == 1);
    CHECK(yyjson_get_bool(yyjson_obj_get(state, "drm_dpms")) == owe_drm_dpms_enabled());
    yyjson_doc_free(doc);

    command("{\"cmd\":\"stop\"}");
    run_ms(50);
    void *unavailable_surface = outputs[0].egl_surface;
    outputs[0].egl_surface = NULL;
    outputs[0].configured = 0;
    video(250);
    run_ms(1400);
    verify(samples[1][2] > 240 && samples[1][0] < 10,
           "an unavailable first output does not block video on another output");
    outputs[0].egl_surface = unavailable_surface;
    outputs[0].configured = 1;
    command("{\"cmd\":\"stop\"}");
    run_ms(50);

    /* Delay transition completion while the MP4 decoder remains available. */
    poll_transition = false;
    video(250);
    run_ms(1400);
    verify(samples[0][2] > 240 && samples[0][0] < 10 &&
           samples[1][2] > 240 && samples[1][0] < 10,
           "a slow transition image cannot leave a playable MP4 black");
    poll_transition = true;
    run_ms(100);
    verify(!owe_still_has_image(app.transition), "a late transition cannot cover recovered video");

    still();
    capture = true;
    video(250);
    run_ms(550);
    capture = false;
    printf("Normal transition: %d and %d blended samples across %d samples\n", blended[0], blended[1], total_frames);
    verify(blended[0] >= 3 && blended[1] >= 3, "both outputs show intermediate colors");
    verify(dark_frames[0] == 0 && dark_frames[1] == 0, "the transition has no dark flash");
    verify(samples[0][2] > 240 && samples[0][0] < 10, "the video replaces the outgoing still");
    verify(!owe_still_has_image(app.transition), "the finished overlay releases its texture");

    /* The shell's still covers the renderer during a handoff, so a held fade
     * waits for transition-start while the video plays below the still. */
    still();
    command("{\"cmd\":\"fade\",\"ms\":250}");
    memset(blended, 0, sizeof(blended));
    snprintf(line, sizeof(line),
             "{\"cmd\":\"load\",\"path\":\"%s/blue.mp4\",\"kind\":\"video\",\"from\":\"%s/red.png\",\"hold\":true}",
             root, root);
    command(line);
    await_video();
    run_ms(500);
    verify(owe_mpv_ready(app.mpv) && blended[0] == 0 && samples[0][0] > 240 && samples[0][2] < 10 &&
           owe_still_has_image(app.transition),
           "a held transition keeps the still opaque over a ready video");
    double held_pos = owe_mpv_time_pos(app.mpv);
    command("{\"cmd\":\"transition-start\"}");
    run_ms(550);
    printf("Held transition: %d and %d blended samples, video at %.2f s at release\n",
           blended[0], blended[1], held_pos);
    verify(held_pos > 0.2, "the video plays while the transition is held");
    verify(blended[0] >= 3 && blended[1] >= 3, "transition-start fades the held still");
    verify(samples[0][2] > 240 && samples[0][0] < 10 && !owe_still_has_image(app.transition),
           "the released transition ends on the video");

    still();
    owe_wayland_set_skipped(&wl, "OWE-TEST-0,OWE-TEST-1");
    video(500);
    run_ms(700);
    memset(blended, 0, sizeof(blended));
    owe_wayland_set_skipped(&wl, "");
    run_ms(800);
    printf("Delayed presentation: %d and %d blended samples\n", blended[0], blended[1]);
    verify(blended[0] >= 3 && blended[1] >= 3, "the transition starts when outputs can present");

    still();
    video(2000);
    run_ms(80);
    command("{\"cmd\":\"stop\"}");
    run_ms(100);
    verify(!owe_still_has_image(app.transition) && !owe_still_busy(app.transition), "stop releases the unfinished overlay");

    still();
    video(0);
    await_video();
    verify(!owe_still_has_image(app.transition) && !owe_still_busy(app.transition), "zero fade skips the overlay");
    verify(samples[0][2] > 240 && samples[0][0] < 10, "zero fade displays the video");

    still();
    video(500);
    run_ms(80);
    command("{\"cmd\":\"pause\"}");
    run_ms(650);
    verify(samples[0][2] > 240 && samples[0][0] < 10 && !owe_still_has_image(app.transition),
           "a paused video completes its transition");
    run_ms(80);
    verify(!outputs[0].frame_callback && !outputs[1].frame_callback,
           "the completed transition stops extra frame callbacks");
    command("{\"cmd\":\"resume\"}");

    still();
    video(250);
    run_ms(80);
    command("{\"cmd\":\"pause\"}");
    callbacks_enabled = false;
    run_ms(400);
    callbacks_enabled = true;
    run_ms(150);
    verify(samples[0][2] > 240 && samples[0][0] < 10 &&
           samples[1][2] > 240 && samples[1][0] < 10,
           "delayed callbacks still present the final frame on both outputs");
    command("{\"cmd\":\"resume\"}");

    still();
    video(2000);
    run_ms(80);
    still();
    verify(!owe_still_has_image(app.transition) && !owe_still_busy(app.transition),
           "a still replacement clears the unfinished overlay");

    video(0);
    await_video();
    poll_still = false;
    snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s/red.png\",\"kind\":\"still\",\"async\":true}", root);
    command(line);
    verify(strcmp(app.current_kind, "video") == 0 && owe_still_busy(app.still),
           "an asynchronous still reply precedes the texture upload");
    command("{\"cmd\":\"pause\"}");
    verify(owe_mpv_is_paused(app.mpv), "pause remains available during a pending still load");
    poll_still = true;
    run_ms(200);
    verify(strcmp(app.current_kind, "still") == 0 && samples[0][0] > 240,
           "the accepted still replaces video after its texture upload");

    command("{\"cmd\":\"fade\",\"ms\":250}");
    snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s/blue.mp4\",\"kind\":\"video\",\"once\":true,\"mute\":true,\"from\":\"%s/red.png\"}", root, root);
    command(line);
    run_ms(300);
    await_video();
    verify(app.intro_waiting && owe_still_has_image(app.transition) &&
           samples[0][0] > 240 && samples[0][2] < 10,
           "a prepared intro holds the outgoing still before handoff");
    memset(blended, 0, sizeof(blended));
    memset(dark_frames, 0, sizeof(dark_frames));
    command("{\"cmd\":\"intro-show\"}");
    run_ms(550);
    verify(owe_mpv_ready(app.mpv) && !owe_mpv_eof(app.mpv),
           "a one-shot video does not inherit the previous media EOF");
    verify(blended[0] >= 3 && dark_frames[0] == 0 && samples[0][2] > 240,
           "the prepared still fades into the intro without a dark frame");
    await_eof();
    run_ms(200);
    verify(owe_mpv_eof(app.mpv) && samples[0][2] > 240,
           "a one-shot video reports EOF while it holds the final frame");
    memset(blended, 0, sizeof(blended));
    memset(dark_frames, 0, sizeof(dark_frames));
    snprintf(line, sizeof(line), "{\"cmd\":\"intro-finish\",\"path\":\"%s/red.png\",\"ms\":250}", root);
    command(line);
    run_ms(550);
    verify(blended[0] >= 3 && dark_frames[0] == 0 && samples[0][0] > 240 &&
           samples[0][2] < 10 && owe_still_has_image(app.transition) &&
           owe_still_fade_done(app.transition),
           "the intro final frame fades into a held matching still");
    /* Frame callbacks keep coming, but the held still must not commit again. */
    run_ms(100);
    swaps = outputs[0].swaps;
    uint64_t held_swaps = outputs[1].swaps;
    run_ms(300);
    verify(outputs[0].swaps == swaps && outputs[1].swaps == held_swaps,
           "a held intro still makes no new commits");
    video(0);
    await_video();
    printf("Loop after intro: ready=%d, paused=%d, eof=%d, position=%.3f\n",
           owe_mpv_ready(app.mpv), owe_mpv_is_paused(app.mpv), owe_mpv_eof(app.mpv), owe_mpv_time_pos(app.mpv));
    verify(!owe_mpv_eof(app.mpv) && owe_mpv_ready(app.mpv),
           "normal playback clears one-shot EOF state");
    double before = owe_mpv_time_pos(app.mpv);
    await_position(before + 0.1);
    verify(!owe_mpv_is_paused(app.mpv) && owe_mpv_time_pos(app.mpv) > before + 0.1,
           "normal playback advances after a one-shot video");

    command("{\"cmd\":\"fade\",\"ms\":250}");
    snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s/blue.mp4\",\"kind\":\"video\",\"from\":\"/no-such-owe-image.png\"}", root);
    command(line);
    await_video();
    verify(owe_mpv_ready(app.mpv) && !owe_still_busy(app.transition) && samples[0][2] > 240,
           "an unavailable optional transition image does not reject a video");

    /* A loop plays as copies of the file. A path with the separators of mpv's
     * EDL syntax still loads, and the position stays within one copy, so it
     * falls back to the start at each wrap the way a single looped file does. */
    {
        char odd[256], log[1024];
        snprintf(odd, sizeof(odd), "%s/a;b%%1,c.mp4", root);
        snprintf(line, sizeof(line), "%s/blue.mp4", root);
        char *copy[] = {"cp", "--", line, odd, NULL};
        CHECK(owe_spawn_capture("cp", copy, log, sizeof(log), 5000) == 0);
        snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\"}", odd);
        command(line);
        await_video();
        double last = 0.0, highest = 0.0;
        bool wrapped = false;
        int64_t deadline = now_ms() + 15000;
        while (!wrapped && now_ms() < deadline) {
            tick();
            double pos = owe_mpv_time_pos(app.mpv);
            if (pos > highest) highest = pos;
            if (pos >= 0 && last > 2.0 && pos < 1.0) wrapped = true;
            if (pos >= 0) last = pos;
        }
        verify(owe_mpv_ready(app.mpv) && !owe_mpv_eof(app.mpv) && wrapped && highest < 3.05 &&
               owe_mpv_loop_copies(app.mpv) > 1,
               "a looping video at a path with ; % and , plays as copies and wraps inside one copy");

        /* mpv expands its window title once per frame. The default title
         * reads the file name, so it would process the whole EDL each time. */
        char *option = mpv_get_property_string(app.mpv->handle, "title");
        verify(option && !strstr(option, "${"), "mpv's window title has no property to expand per frame");
        mpv_free(option);
        unlink(odd);

        /* Across a copy boundary the last frame (green) goes straight to the
         * first (red), and both stay up like any other frame: at 10 fps a
         * frame covers several draws. loop-file held the last frame a frame
         * too long and then passed the first in a few milliseconds. */
        char seam[256];
        snprintf(seam, sizeof(seam), "%s/seam.mp4", root);
        char *clip[] = {"ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                        "color=red:s=128x72:r=10:d=0.1[a];color=blue:s=128x72:r=10:d=0.8[b];"
                        "color=green:s=128x72:r=10:d=0.1[c];[a][b][c]concat=n=3",
                        "-c:v", "libx264", "-threads", "1", "-pix_fmt", "yuv420p", seam, NULL};
        CHECK(owe_spawn_capture("ffmpeg", clip, log, sizeof(log), 10000) == 0);
        snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\"}", seam);
        command(line);
        await_video();
        /* Runs of the same colour at the centre: 'r', 'g', 'b'. */
        char colour[512];
        int length[512], runs = 0;
        int64_t seam_deadline = now_ms() + 8000;
        while (runs < 500 && now_ms() < seam_deadline) {
            tick();
            char c = samples[0][0] > 150 && samples[0][1] < 100 ? 'r' :
                     samples[0][1] > 80 && samples[0][0] < 100 && samples[0][2] < 100 ? 'g' :
                     samples[0][2] > 150 && samples[0][0] < 100 ? 'b' : '?';
            if (runs > 0 && colour[runs - 1] == c) length[runs - 1]++;
            else { colour[runs] = c; length[runs] = 1; runs++; }
            if (runs >= 6 && colour[runs - 1] == 'b' && colour[runs - 2] == 'r' && colour[runs - 3] == 'g' &&
                colour[runs - 4] == 'b') break;
        }
        /* Compared with each other, so a slow machine drawing less often
         * scales both: loop-file gave the last frame 9 draws and the first 4. */
        bool seam_ok = runs >= 4 && colour[runs - 3] == 'g' && colour[runs - 2] == 'r' &&
                       length[runs - 3] >= 2 && length[runs - 2] * 4 >= length[runs - 3] * 3;
        printf("Seam: last frame %d draws, first frame %d draws\n", runs >= 3 ? length[runs - 3] : 0,
               runs >= 2 ? length[runs - 2] : 0);
        verify(seam_ok, "a looping video goes from its last frame straight to its first, each shown like any other frame");
        unlink(seam);

        /* A file whose timestamps start later would lose its tail on every
         * copy, so it loops on its own. */
        char late[256];
        snprintf(late, sizeof(late), "%s/late.mp4", root);
        char *mp4[] = {"ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=blue:s=128x72:r=30:d=3",
                       "-c:v", "libx264", "-threads", "1", "-pix_fmt", "yuv420p",
                       "-output_ts_offset", "0.2", late, NULL};
        CHECK(owe_spawn_capture("ffmpeg", mp4, log, sizeof(log), 10000) == 0);
        snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\"}", late);
        command(line);
        await_video();
        await_position(0.5);
        verify(owe_mpv_ready(app.mpv) && owe_mpv_loop_copies(app.mpv) == 1 && owe_mpv_time_pos(app.mpv) > 0.5,
               "a looping video whose timestamps start after 0 plays on its own");
        unlink(late);

        /* Audio that ends before the video would rush the video's tail on
         * every copy, so a file with sound loops on its own too. */
        char sound[256];
        snprintf(sound, sizeof(sound), "%s/sound.mp4", root);
        char *av[] = {"ffmpeg", "-v", "error", "-f", "lavfi", "-i", "color=blue:s=128x72:r=30:d=3",
                      "-f", "lavfi", "-i", "sine=d=2", "-c:v", "libx264", "-threads", "1",
                      "-pix_fmt", "yuv420p", "-c:a", "aac", sound, NULL};
        CHECK(owe_spawn_capture("ffmpeg", av, log, sizeof(log), 10000) == 0);
        snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\",\"mute\":true}", sound);
        command(line);
        await_video();
        await_position(0.5);
        verify(owe_mpv_ready(app.mpv) && owe_mpv_loop_copies(app.mpv) == 1 && owe_mpv_time_pos(app.mpv) > 0.5,
               "a looping video with an audio track plays on its own");
        unlink(sound);
    }

    command("{\"cmd\":\"park\"}");
    swaps = outputs[0].swaps;
    snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s/blue.mp4\",\"kind\":\"video\",\"prepare\":true,\"mute\":true}", root);
    command(line);
    await_video();
    run_ms(200);
    verify(owe_mpv_ready(app.mpv) && owe_mpv_is_paused(app.mpv) && owe_mpv_time_pos(app.mpv) == 0 && outputs[0].swaps == swaps,
           "a prepared opening frame stays paused and never reaches a wallpaper surface");
    command("{\"cmd\":\"intro-start\"}");
    await_position(0.1);
    verify(app.intro && !app.preparing && !owe_mpv_is_paused(app.mpv) && outputs[0].swaps > swaps,
           "starting a prepared intro resumes moving video on the existing renderer");
    {
        char snapshot[256], magic[3];
        int w, h, max;
        unsigned char pixel[3];
        snprintf(snapshot, sizeof(snapshot), "%s/outgoing.ppm", root);
        snprintf(line, sizeof(line), "{\"cmd\":\"snapshot\",\"path\":\"%s\"}", snapshot);
        /* Dirty pack state left on the shared context must not corrupt readback. */
        owe_egl_make_current(app.egl);
        glPixelStorei(GL_PACK_ROW_LENGTH, 7);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 3);
        command(line);
        FILE *file = fopen(snapshot, "rb");
        CHECK(file && fscanf(file, "%2s %d %d %d", magic, &w, &h, &max) == 4);
        CHECK(fgetc(file) == '\n' && fread(pixel, 1, 3, file) == 3);
        fclose(file);
        verify(strcmp(magic, "P6") == 0 && w == 128 && h == 72 && max == 255 && pixel[0] < 10 && pixel[2] > 240,
               "an outgoing snapshot contains the current video frame rather than its final still");
        verify(owe_mpv_snapshot(app.mpv, snapshot, 128, 72) != 0,
               "a snapshot never overwrites an existing file");
        unlink(snapshot);

        verify_mixed_snapshot(128, 72, "mixed-orientation outputs keep the video aspect ratio in outgoing snapshots");
    }
    await_eof();
    verify(owe_mpv_eof(app.mpv), "a prepared intro plays once rather than looping");

    /* A theme intro with a matching theme loop chains directly into the loop
     * in one EDL: its last frame runs straight into the loop's first frame
     * without a held still or dark flash, and the loop never replays the intro. */
    {
        char intro_clip[256], loop_clip[256], corrupt_loop[256], log[1024];
        snprintf(intro_clip, sizeof(intro_clip), "%s/intro-seam.mp4", root);
        snprintf(loop_clip, sizeof(loop_clip), "%s/loop-seam.mp4", root);
        snprintf(corrupt_loop, sizeof(corrupt_loop), "%s/loop-corrupt.mp4", root);
        char *mk_intro[] = {"ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                            "color=red:s=128x72:r=10:d=0.4[a];color=green:s=128x72:r=10:d=0.1[b];[a][b]concat=n=2",
                            "-c:v", "libx264", "-threads", "1", "-pix_fmt", "yuv420p", intro_clip, NULL};
        char *mk_loop[] = {"ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                           "color=blue:s=128x72:r=10:d=0.1[a];color=yellow:s=128x72:r=10:d=0.4[b];[a][b]concat=n=2",
                           "-c:v", "libx264", "-threads", "1", "-pix_fmt", "yuv420p", loop_clip, NULL};
        CHECK(owe_spawn_capture("ffmpeg", mk_intro, log, sizeof(log), 10000) == 0);
        CHECK(owe_spawn_capture("ffmpeg", mk_loop, log, sizeof(log), 10000) == 0);

        snprintf(line, sizeof(line),
                 "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\",\"once\":true,\"mute\":true,\"next\":\"%s\"}",
                 intro_clip, loop_clip);
        command(line);
        await_video();
        char colour[512];
        int length[512], runs = 0;
        bool saw_dark = false;
        bool saw_red_after_loop = false;
        bool saw_intro_red = false;
        bool entered_loop = false;
        int64_t chain_deadline = now_ms() + 8000;
        while (runs < 500 && now_ms() < chain_deadline) {
            tick();
            unsigned char r = samples[0][0], g = samples[0][1], b = samples[0][2];
            char c = r > 150 && g > 150 && b < 100 ? 'y' :
                     r > 150 && g < 100 && b < 100 ? 'r' :
                     g > 80 && r < 100 && b < 100 ? 'g' :
                     b > 150 && r < 100 && g < 100 ? 'b' : '?';
            if (r + g + b < 80) saw_dark = true;
            if (c == 'r') saw_intro_red = true;
            if (saw_intro_red && (c == 'b' || c == 'y')) entered_loop = true;
            if (entered_loop && c == 'r') saw_red_after_loop = true;
            if (runs > 0 && colour[runs - 1] == c) length[runs - 1]++;
            else { colour[runs] = c; length[runs] = 1; runs++; }
            if (runs >= 5 && colour[runs - 1] == 'y' && colour[runs - 2] == 'b' &&
                colour[runs - 3] == 'y' && colour[runs - 4] == 'b') break;
        }
        int seam_idx = -1;
        for (int k = 1; k + 1 < runs; k++) {
            if (colour[k - 1] == 'r' && colour[k] == 'g' && colour[k + 1] == 'b') {
                seam_idx = k;
                break;
            }
        }
        bool seam_smooth = seam_idx > 0 && length[seam_idx] >= 1 &&
                           length[seam_idx + 1] >= 1 &&
                           length[seam_idx] <= length[seam_idx + 1] * 3 + 2;
        printf("Chained intro->loop seam: idx=%d green=%d blue=%d runs=%d app.intro=%d path=%s pos=%.3f\n",
               seam_idx, seam_idx > 0 ? length[seam_idx] : 0,
               seam_idx > 0 ? length[seam_idx + 1] : 0, runs, app.intro, app.current_path,
               owe_mpv_time_pos(app.mpv));
        verify(seam_smooth && !saw_dark && !saw_red_after_loop,
               "a chained intro flows directly from its last frame into the loop without a held frame or replay");
        verify(!app.intro && strcmp(app.current_path, loop_clip) == 0 &&
               owe_mpv_ready(app.mpv) && !owe_mpv_eof(app.mpv) &&
               owe_mpv_time_pos(app.mpv) >= 0.0 && owe_mpv_time_pos(app.mpv) < 0.6,
               "chained handoff updates renderer state and folds loop position into one copy");
        {
            char *option = mpv_get_property_string(app.mpv->handle, "title");
            verify(option && strcmp(option, "owe") == 0 && !strstr(option, "${"),
                   "a chained intro-to-loop EDL keeps mpv's constant window title");
            mpv_free(option);
        }

        /* Seek to the last copy of playlist item 0 and verify it advances to
         * playlist item 1 (the pure-loop EDL) without replaying the intro, then
         * seek to the end of item 1 and verify loop-file=inf repeats the loop
         * with time_pos folded into one copy. */
        {
            char pos_arg[64];
            double tail0 = app.mpv->intro_length + app.mpv->copy_length * (app.mpv->repeats - 1) + 0.1;
            snprintf(pos_arg, sizeof(pos_arg), "%.3f", tail0);
            const char *seek0[] = {"seek", pos_arg, "absolute", NULL};
            CHECK(mpv_command(app.mpv->handle, seek0) >= 0);
            bool reached_item1 = false;
            bool replayed_intro = false;
            int64_t wrap_deadline = now_ms() + 8000;
            while (now_ms() < wrap_deadline) {
                tick();
                unsigned char r = samples[0][0], g = samples[0][1], b = samples[0][2];
                if (r > 150 && g < 100 && b < 100) replayed_intro = true;
                if (app.mpv->playlist_pos == 1 && owe_mpv_ready(app.mpv) &&
                    app.mpv->intro_length == 0.0) {
                    reached_item1 = true;
                    break;
                }
            }
            verify(reached_item1 && !replayed_intro && !app.intro && !owe_mpv_eof(app.mpv) &&
                   strcmp(app.current_path, loop_clip) == 0 &&
                   owe_mpv_time_pos(app.mpv) >= 0.0 && owe_mpv_time_pos(app.mpv) < 0.6,
                   "chained playback advances to the pure-loop playlist item without replaying the intro");

            double tail1 = app.mpv->copy_length * (app.mpv->repeats - 1) + 0.1;
            snprintf(pos_arg, sizeof(pos_arg), "%.3f", tail1);
            const char *seek1[] = {"seek", pos_arg, "absolute", NULL};
            CHECK(mpv_command(app.mpv->handle, seek1) >= 0);
            bool wrapped_item1 = false;
            int64_t repeat_deadline = now_ms() + 8000;
            while (now_ms() < repeat_deadline) {
                tick();
                unsigned char r = samples[0][0], g = samples[0][1], b = samples[0][2];
                if (r > 150 && g < 100 && b < 100) replayed_intro = true;
                double raw = -1.0;
                if (mpv_get_property(app.mpv->handle, "time-pos", MPV_FORMAT_DOUBLE, &raw) >= 0 &&
                    raw >= 0.0 && raw < app.mpv->copy_length * 2.0) {
                    wrapped_item1 = true;
                    break;
                }
            }
            verify(wrapped_item1 && !replayed_intro && !owe_mpv_eof(app.mpv) &&
                   owe_mpv_ready(app.mpv) && app.mpv->playlist_pos == 1 &&
                   owe_mpv_time_pos(app.mpv) >= 0.0 && owe_mpv_time_pos(app.mpv) < 0.6,
                   "the pure-loop playlist item repeats indefinitely without replaying the intro");
        }

        /* A prepared login intro with a chained loop stays paused offscreen,
         * then plays straight through into the loop on intro-start. */
        command("{\"cmd\":\"park\"}");
        swaps = outputs[0].swaps;
        snprintf(line, sizeof(line),
                 "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\",\"prepare\":true,\"mute\":true,\"next\":\"%s\"}",
                 intro_clip, loop_clip);
        command(line);
        await_video();
        run_ms(150);
        verify(app.preparing && owe_mpv_is_paused(app.mpv) && outputs[0].swaps == swaps,
               "a prepared chained intro stays paused offscreen");
        command("{\"cmd\":\"intro-start\"}");
        int64_t prep_deadline = now_ms() + 8000;
        while ((app.intro || strcmp(app.current_path, loop_clip) != 0) && now_ms() < prep_deadline) tick();
        verify(!app.intro && strcmp(app.current_path, loop_clip) == 0 &&
               owe_mpv_ready(app.mpv) && !owe_mpv_eof(app.mpv) && outputs[0].swaps > swaps,
               "a prepared chained intro hands off directly into its loop after intro-start");

        /* A theme switch renames the loop between preparing and starting. The
         * loop plays under its new name, in the later playlist item too. */
        {
            char moved_loop[sizeof(loop_clip) + 8], pos_arg[64], fd_path[64];
            command("{\"cmd\":\"park\"}");
            int loop_fd = open(loop_clip, O_RDONLY | O_CLOEXEC);
            CHECK(loop_fd >= 0);
            snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", loop_fd);
            snprintf(line, sizeof(line),
                     "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\",\"prepare\":true,\"mute\":true,\"next\":\"%s\"}",
                     intro_clip, fd_path);
            command(line);
            /* Rename immediately after load, before the decoder reaches ready,
             * matching a theme switch that moves its staged directory right
             * after owe intro-prepare returns. */
            snprintf(moved_loop, sizeof(moved_loop), "%s.moved", loop_clip);
            CHECK(rename(loop_clip, moved_loop) == 0);
            await_video();
            snprintf(line, sizeof(line), "{\"cmd\":\"intro-start\",\"next\":\"%s\"}", moved_loop);
            command(line);
            close(loop_fd);
            int64_t moved_deadline = now_ms() + 8000;
            while ((app.intro || strcmp(app.current_path, moved_loop) != 0) && now_ms() < moved_deadline) tick();
            bool followed = !app.intro && strcmp(app.current_path, moved_loop) == 0;
            snprintf(pos_arg, sizeof(pos_arg), "%.3f",
                     app.mpv->intro_length + app.mpv->copy_length * (app.mpv->repeats - 1) + 0.1);
            const char *seek[] = {"seek", pos_arg, "absolute", NULL};
            CHECK(mpv_command(app.mpv->handle, seek) >= 0);
            moved_deadline = now_ms() + 8000;
            while (!(app.mpv->playlist_pos == 1 && owe_mpv_ready(app.mpv) && app.mpv->intro_length == 0.0) &&
                   now_ms() < moved_deadline) tick();
            verify(followed && app.mpv->playlist_pos == 1 && owe_mpv_ready(app.mpv) && !*app.mpv->error,
                   "a loop renamed after its intro was prepared still follows it and repeats");
            CHECK(rename(moved_loop, loop_clip) == 0);
        }

        /* A chained loop whose container header is valid but whose video frames
         * are corrupt still lets the intro play, then reports EOF + next_failed. */
        FILE *in = fopen(loop_clip, "rb");
        CHECK(in);
        CHECK(fseek(in, 0, SEEK_END) == 0);
        long sz = ftell(in);
        CHECK(sz > 64);
        rewind(in);
        unsigned char *buf = malloc((size_t)sz);
        CHECK(buf && fread(buf, 1, (size_t)sz, in) == (size_t)sz);
        fclose(in);
        for (long i = 4; i + 4 < sz; i++) {
            if (memcmp(buf + i, "mdat", 4) == 0) {
                unsigned msize = ((unsigned)buf[i - 4] << 24) | ((unsigned)buf[i - 3] << 16) |
                                 ((unsigned)buf[i - 2] << 8) | (unsigned)buf[i - 1];
                for (unsigned j = 4; j < msize && i + (long)j < sz; j++) buf[i + (long)j] = 0;
                break;
            }
        }
        FILE *out = fopen(corrupt_loop, "wb");
        CHECK(out && fwrite(buf, 1, (size_t)sz, out) == (size_t)sz && fclose(out) == 0);
        free(buf);
        snprintf(line, sizeof(line),
                 "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\",\"once\":true,\"mute\":true,\"next\":\"%s\"}",
                 intro_clip, corrupt_loop);
        command(line);
        await_eof();
        verify(owe_mpv_eof(app.mpv) && owe_mpv_next_failed(app.mpv) && app.intro &&
               strcmp(app.current_path, intro_clip) == 0,
               "a corrupt chained loop still finishes the intro and reports next_failed");

        /* Internal source chapters in an intro MP4 or MKV must not trigger an
         * early switch to the loop (even when the loop also has a chapter at 0
         * or fails to decode any frames). */
        {
            char intro_meta[256], loop_meta[256], intro_ch_mp4[256], intro_ch_mkv[256], loop_ch_mp4[256];
            snprintf(intro_meta, sizeof(intro_meta), "%s/intro-chapters.txt", root);
            snprintf(loop_meta, sizeof(loop_meta), "%s/loop-chapters.txt", root);
            snprintf(intro_ch_mp4, sizeof(intro_ch_mp4), "%s/intro-chapters.mp4", root);
            snprintf(intro_ch_mkv, sizeof(intro_ch_mkv), "%s/intro-chapters.mkv", root);
            snprintf(loop_ch_mp4, sizeof(loop_ch_mp4), "%s/loop-chapters.mp4", root);
            FILE *mf = fopen(intro_meta, "wb");
            CHECK(mf);
            fputs(";FFMETADATA1\n"
                  "[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=200\ntitle=Start\n"
                  "[CHAPTER]\nTIMEBASE=1/1000\nSTART=200\nEND=400\ntitle=Mid\n"
                  "[CHAPTER]\nTIMEBASE=1/1000\nSTART=400\nEND=500\ntitle=End\n",
                  mf);
            CHECK(fclose(mf) == 0);
            mf = fopen(loop_meta, "wb");
            CHECK(mf);
            fputs(";FFMETADATA1\n"
                  "[CHAPTER]\nTIMEBASE=1/1000\nSTART=0\nEND=250\ntitle=Loop Start\n"
                  "[CHAPTER]\nTIMEBASE=1/1000\nSTART=250\nEND=500\ntitle=Loop Mid\n",
                  mf);
            CHECK(fclose(mf) == 0);

            char *mk_ch_mp4[] = {
                "ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                "color=red:s=128x72:r=10:d=0.4[a];color=green:s=128x72:r=10:d=0.1[b];[a][b]concat=n=2",
                "-f", "ffmetadata", "-i", intro_meta, "-map", "0:v", "-map_chapters", "1",
                "-c:v", "libx264", "-threads", "1", "-pix_fmt", "yuv420p", intro_ch_mp4, NULL
            };
            char *mk_ch_mkv[] = {
                "ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                "color=red:s=128x72:r=10:d=0.4[a];color=green:s=128x72:r=10:d=0.1[b];[a][b]concat=n=2",
                "-f", "ffmetadata", "-i", intro_meta, "-map", "0:v", "-map_chapters", "1",
                "-c:v", "libx264", "-threads", "1", "-pix_fmt", "yuv420p", intro_ch_mkv, NULL
            };
            char *mk_loop_ch[] = {
                "ffmpeg", "-v", "error", "-f", "lavfi", "-i",
                "color=blue:s=128x72:r=10:d=0.1[a];color=yellow:s=128x72:r=10:d=0.4[b];[a][b]concat=n=2",
                "-f", "ffmetadata", "-i", loop_meta, "-map", "0:v", "-map_chapters", "1",
                "-c:v", "libx264", "-threads", "1", "-pix_fmt", "yuv420p", loop_ch_mp4, NULL
            };
            CHECK(owe_spawn_capture("ffmpeg", mk_ch_mp4, log, sizeof(log), 10000) == 0);
            CHECK(owe_spawn_capture("ffmpeg", mk_ch_mkv, log, sizeof(log), 10000) == 0);
            CHECK(owe_spawn_capture("ffmpeg", mk_loop_ch, log, sizeof(log), 10000) == 0);

            const char *chapter_intros[] = {intro_ch_mp4, intro_ch_mkv};
            const char *chapter_labels[] = {
                "an MP4 intro with internal chapters hands off only when the loop segment begins",
                "an MKV intro with internal chapters hands off only when the loop segment begins",
            };
            for (int ci = 0; ci < 2; ci++) {
                snprintf(line, sizeof(line),
                         "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\",\"once\":true,\"mute\":true,\"next\":\"%s\"}",
                         chapter_intros[ci], loop_ch_mp4);
                command(line);
                await_video();
                bool early_handoff = false;
                bool saw_mid_chapter_as_intro = false;
                bool handed_off = false;
                int64_t ch_deadline = now_ms() + 8000;
                while (now_ms() < ch_deadline) {
                    tick();
                    unsigned char r = samples[0][0], g = samples[0][1], b = samples[0][2];
                    bool is_intro_color = (r > 150 && g < 100 && b < 100) ||
                                          (g > 80 && r < 100 && b < 100);
                    if (app.intro && app.mpv->loop_chapter > 1 &&
                        app.mpv->chapter >= 1 && app.mpv->chapter < app.mpv->loop_chapter) {
                        saw_mid_chapter_as_intro = true;
                    }
                    if (!app.intro && is_intro_color) early_handoff = true;
                    if (!app.intro && strcmp(app.current_path, loop_ch_mp4) == 0 &&
                        ((b > 150 && r < 100 && g < 100) || (r > 150 && g > 150 && b < 100))) {
                        handed_off = true;
                        break;
                    }
                }
                verify(handed_off && !early_handoff && saw_mid_chapter_as_intro &&
                       app.mpv->loop_chapter > 1 && !owe_mpv_eof(app.mpv) &&
                       owe_mpv_time_pos(app.mpv) >= 0.0 && owe_mpv_time_pos(app.mpv) < 0.6,
                       chapter_labels[ci]);
            }

            snprintf(line, sizeof(line),
                     "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\",\"once\":true,\"mute\":true,\"next\":\"%s\"}",
                     intro_ch_mp4, corrupt_loop);
            command(line);
            await_eof();
            verify(owe_mpv_eof(app.mpv) && owe_mpv_next_failed(app.mpv) && app.intro &&
                   app.mpv->loop_chapter > 1 && strcmp(app.current_path, intro_ch_mp4) == 0,
                   "an intro with internal chapters and a corrupt loop still reports next_failed");

            unlink(intro_meta);
            unlink(loop_meta);
            unlink(intro_ch_mp4);
            unlink(intro_ch_mkv);
            unlink(loop_ch_mp4);
        }

        /* An unreadable optional next loop never rejects the intro load. */
        snprintf(line, sizeof(line),
                 "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\",\"once\":true,\"mute\":true,\"next\":\"/no-such-owe-loop.mp4\"}",
                 intro_clip);
        command(line);
        await_eof();
        verify(owe_mpv_eof(app.mpv) && !owe_mpv_next_failed(app.mpv) && app.intro,
               "an unavailable optional next loop falls back to a normal one-shot intro");

        unlink(intro_clip);
        unlink(loop_clip);
        unlink(corrupt_loop);
    }

    command("{\"cmd\":\"park\"}");
    swaps = outputs[0].swaps;
    run_ms(100);
    verify(!owe_mpv_has_video(app.mpv) && !owe_still_has_image(app.still) && outputs[0].swaps == swaps,
           "parking unloads decoded media without presenting black");

    /* A 90-degree rotated landscape clip (128x72 coded) must snapshot at its
     * post-rotation portrait dimensions (72x128) on mixed-orientation outputs. */
    {
        char src[256], rotated[256], log[2048] = "";
        snprintf(src, sizeof(src), "%s/blue.mp4", root);
        snprintf(rotated, sizeof(rotated), "%s/rotated.mp4", root);
        char *rot_cmd[] = {"ffmpeg", "-v", "error", "-y", "-display_rotation", "90",
                           "-i", src, "-c", "copy", rotated, NULL};
        char *rot_fallback[] = {"ffmpeg", "-v", "error", "-y", "-i", src,
                                "-c", "copy", "-metadata:s:v:0", "rotate=90", rotated, NULL};
        if (owe_spawn_capture("ffmpeg", rot_cmd, log, sizeof(log), 10000) != 0 &&
            owe_spawn_capture("ffmpeg", rot_fallback, log, sizeof(log), 10000) != 0) {
            unlink(rotated);
            printf("SKIP: rotated video snapshot check (ffmpeg could not tag rotation: %s)\n", log);
            fflush(stdout);
        } else {
            command("{\"cmd\":\"fade\",\"ms\":0}");
            snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s\",\"kind\":\"video\"}", rotated);
            command(line);
            await_video();
            verify_mixed_snapshot(72, 128, "a 90-degree rotated landscape video snapshots at portrait dimensions");
            unlink(rotated);
            command("{\"cmd\":\"park\"}");
        }
    }

    /* A fading still lets the compositor blend it. After the fade, the still
     * has no transparent pixel, so each output marks its surface opaque. */
    command("{\"cmd\":\"fade\",\"ms\":250}");
    snprintf(line, sizeof(line), "{\"cmd\":\"load\",\"path\":\"%s/red.png\",\"kind\":\"still\"}", root);
    command(line);
    {
        int64_t deadline = now_ms() + 5000;
        while (!owe_still_has_image(app.still) && now_ms() < deadline) tick();
    }
    run_ms(60);
    bool fade_opaque = outputs[0].opaque || outputs[1].opaque;
    run_ms(400);
    verify(!fade_opaque && outputs[0].opaque && outputs[1].opaque && owe_still_opaque(app.still),
           "a still marks the surface opaque only after its fade");

    close(client);
    owe_render_ipc_free(app.ipc);
    owe_still_free(app.transition);
    owe_still_free(app.still);
    owe_mpv_free(app.mpv);
    for (int i = 0; i < 2; i++) {
        if (outputs[i].frame_callback) wl_callback_destroy(outputs[i].frame_callback);
        wl_proxy_destroy((struct wl_proxy *)outputs[i].surface);
        owe_egl_destroy_output(app.egl, &outputs[i]);
    }
    owe_egl_free(app.egl);
    wl_display_disconnect(wl.display);
    close(peer);
    char log[1024];
    char *remove[] = {"rm", "-rf", "--", root, NULL};
    CHECK(owe_spawn_capture("rm", remove, log, sizeof(log), 5000) == 0);
    return failures ? 1 : 0;
}
