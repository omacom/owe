#include <stdbool.h>
#include <epoxy/gl.h>
#include <EGL/egl.h>
#include <wayland-egl.h>

/* Record whether a window is given its size before or after its surface is
 * first made current, and whether swap interval 0 is applied once per surface. */
static int window_resizes;
static int resized_w;
static int resized_h;
static bool current_before_resize;
static EGLSurface watched_surface;
static int swap_interval_calls;
static EGLint last_swap_interval;
static EGLSurface swap_interval_surface;
static EGLBoolean test_make_current(EGLDisplay display, EGLSurface draw, EGLSurface read, EGLContext context) {
    if (draw == watched_surface && draw != EGL_NO_SURFACE && !window_resizes) current_before_resize = true;
    return eglMakeCurrent(display, draw, read, context);
}
static EGLBoolean test_swap_interval(EGLDisplay display, EGLint interval) {
    swap_interval_calls++;
    last_swap_interval = interval;
    swap_interval_surface = eglGetCurrentSurface(EGL_DRAW);
    return eglSwapInterval(display, interval);
}
static void test_window_resize(struct wl_egl_window *window, int width, int height, int dx, int dy) {
    (void)window;
    (void)dx;
    (void)dy;
    window_resizes++;
    resized_w = width;
    resized_h = height;
}

#define eglMakeCurrent test_make_current
#define eglSwapInterval test_swap_interval
#define wl_egl_window_resize test_window_resize
#include "../src/render/egl.c"
#undef eglMakeCurrent
#undef eglSwapInterval
#undef wl_egl_window_resize
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

void owe_output_buffer_size(const owe_output_t *out, int *w, int *h) { *w = out->width; *h = out->height; }

/* Desktop OpenGL and OpenGL ES must pass the same checks, because drivers on
 * ARM SoCs can expose only OpenGL ES. */
static void check_api(EGLDisplay display, bool gles) {
    CHECK(eglBindAPI(gles ? EGL_OPENGL_ES_API : EGL_OPENGL_API));
    EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                      gles ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_BIT, EGL_NONE};
    EGLint es_attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
    EGLConfig config;
    EGLint count;
    CHECK(eglChooseConfig(display, attrs, &config, 1, &count) && count == 1);
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, gles ? es_attrs : NULL);
    CHECK(context != EGL_NO_CONTEXT);
    EGLint size[] = {EGL_WIDTH, 2, EGL_HEIGHT, 2, EGL_NONE};
    EGLSurface surface = eglCreatePbufferSurface(display, config, size);
    CHECK(surface != EGL_NO_SURFACE);
    CHECK(eglMakeCurrent(display, surface, surface, context));
    struct owe_egl egl = {.display = display, .context = context, .current = surface, .gles = gles};
    CHECK(owe_egl_make_current(&egl) == 0);
    CHECK(eglGetCurrentSurface(EGL_DRAW) == surface && egl.current == surface);
    owe_output_t output = {.egl_surface = surface};
    owe_egl_destroy_output(&egl, &output);
    CHECK(!output.egl_surface && egl.current == EGL_NO_SURFACE);
    CHECK(eglGetCurrentSurface(EGL_DRAW) == EGL_NO_SURFACE);
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(owe_egl_make_current(&egl) == 0);
    CHECK(eglGetCurrentContext() == context);
    CHECK(compile_shader(GL_FRAGMENT_SHADER, gles, "invalid shader") == 0);
    CHECK(blit_init(&egl.blit, gles) == 0);
    GLint max_size = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_size);
    const uint8_t rgba[] = {255, 0, 0, 255};
    CHECK(owe_egl_tex_from_rgba(&egl, rgba, max_size + 1, 1) == 0);
    GLuint texture = owe_egl_tex_from_rgba(&egl, rgba, 1, 1);
    CHECK(texture && glIsTexture(texture));
    owe_egl_tex_free(&egl, texture);
    /* A context first made current without a surface can keep GL_NONE as the
     * default framebuffer's draw and read buffers, as NVIDIA does. Binding an
     * output must still draw to its back buffer. */
    const GLenum none = GL_NONE;
    if (gles) glDrawBuffers(1, &none);
    else glDrawBuffer(GL_NONE);
    glReadBuffer(GL_NONE);
    EGLSurface window = eglCreatePbufferSurface(display, config, size);
    CHECK(window != EGL_NO_SURFACE);
    owe_output_t drawn = {.egl_surface = window, .width = 2, .height = 2, .scale = 1};
    CHECK(owe_egl_prepare_output(&egl, &drawn) == 0);
    GLint draw_buffer = 0;
    GLint read_buffer = 0;
    glGetIntegerv(GL_DRAW_BUFFER0, &draw_buffer);
    glGetIntegerv(GL_READ_BUFFER, &read_buffer);
    CHECK(draw_buffer == GL_BACK && read_buffer == GL_BACK);
    /* The blit shader must draw the texture even after libmpv leaves scissor,
     * cull, color mask, unpack, or sampler state modified on the shared context. */
    const uint8_t rgba2x2[] = {
        255, 0, 0, 255,   255, 0, 0, 255,
        255, 0, 0, 255,   255, 0, 0, 255,
    };
    GLuint dirty_sampler = 0;
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 1);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 1);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 1);
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, 1, 1);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT_AND_BACK);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    if (gles || epoxy_gl_version() >= 33) {
        glGenSamplers(1, &dirty_sampler);
        glSamplerParameteri(dirty_sampler, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glBindSampler(0, dirty_sampler);
    }
    texture = owe_egl_tex_from_rgba(&egl, rgba2x2, 2, 2);
    CHECK(texture);
    owe_egl_draw_texture(&egl, &drawn, texture, 1.0f, 2, 2);
    uint8_t pixel[4] = {0};
    glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
    CHECK(pixel[0] == 255 && pixel[1] == 0 && pixel[2] == 0 && pixel[3] == 255);
    if (dirty_sampler) glDeleteSamplers(1, &dirty_sampler);
    owe_egl_tex_free(&egl, texture);
    CHECK(glGetError() == GL_NO_ERROR);
    owe_egl_destroy_output(&egl, &drawn);
    /* A new output's window must have its size before its surface is first made
     * current. Mesa takes the surface's first buffer at the size the window has
     * then, so a later resize leaves the first frame in the 64x64 the window is
     * created with. */
    EGLSurface fresh = eglCreatePbufferSurface(display, config, size);
    CHECK(fresh != EGL_NO_SURFACE);
    owe_output_t sized = {.egl_surface = fresh, .egl_window = (struct wl_egl_window *)&sized,
                          .egl_w = 64, .egl_h = 64, .width = 1920, .height = 1080, .scale = 1};
    watched_surface = fresh;
    window_resizes = 0;
    current_before_resize = false;
    swap_interval_calls = 0;
    last_swap_interval = -1;
    swap_interval_surface = EGL_NO_SURFACE;
    CHECK(owe_egl_prepare_output(&egl, &sized) == 0);
    CHECK(window_resizes == 1 && resized_w == 1920 && resized_h == 1080);
    CHECK(!current_before_resize);
    CHECK(swap_interval_calls == 1 && last_swap_interval == 0 && swap_interval_surface == fresh);
    CHECK(owe_egl_prepare_output(&egl, &sized) == 0);
    CHECK(window_resizes == 1 && swap_interval_calls == 1);
    /* Rebinding the same output surface after switching away must not repeat
     * eglSwapInterval, and destroying the output must reset the flag. */
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
    egl.current = EGL_NO_SURFACE;
    CHECK(owe_egl_prepare_output(&egl, &sized) == 0);
    CHECK(swap_interval_calls == 1);
    /* An unconfigured 0x0 output must never call wl_egl_window_resize(0, 0). */
    sized.width = 0;
    sized.height = 0;
    CHECK(owe_egl_prepare_output(&egl, &sized) == 0);
    CHECK(window_resizes == 1);
    watched_surface = EGL_NO_SURFACE;
    sized.egl_window = NULL;
    owe_egl_destroy_output(&egl, &sized);
    CHECK(!sized.swap_interval_set);
    glDeleteBuffers(1, &egl.blit.vbo);
    glDeleteVertexArrays(1, &egl.blit.vao);
    glDeleteProgram(egl.blit.prog);
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroyContext(display, context));
    printf("%s context reuse and output release passed\n", gles ? "OpenGL ES" : "OpenGL");
}

static EGLBoolean mock_query_ok = EGL_TRUE;
static EGLDeviceEXT mock_device = (EGLDeviceEXT)0x1;
static const char *mock_device_exts = NULL;
static const char *mock_render_node = NULL;

static EGLBoolean mock_query_display_attrib(EGLDisplay display, EGLint attribute, EGLAttrib *value) {
    (void)display;
    if (!mock_query_ok || attribute != EGL_DEVICE_EXT) {
        return EGL_FALSE;
    }
    *value = (EGLAttrib)mock_device;
    return EGL_TRUE;
}

static const char *mock_query_device_string(EGLDeviceEXT device, EGLint name) {
    if (device != mock_device) {
        return NULL;
    }
    if (name == EGL_EXTENSIONS) {
        return mock_device_exts;
    }
    if (name == EGL_DRM_RENDER_NODE_FILE_EXT) {
        return mock_render_node;
    }
    return NULL;
}

static void check_render_node(EGLDisplay display) {
    struct owe_egl egl = {0};
    char small_buf[8];

    CHECK(has_egl_extension("EGL_EXT_device_query", "EGL_EXT_device_query"));
    CHECK(has_egl_extension("EGL_EXT_client_extensions EGL_EXT_device_query EGL_KHR_debug",
                            "EGL_EXT_device_query"));
    CHECK(!has_egl_extension("EGL_EXT_device_query_name", "EGL_EXT_device_query"));
    CHECK(!has_egl_extension("EGL_EXT_device_drm_render_node", "EGL_EXT_device_drm"));
    CHECK(!has_egl_extension(NULL, "EGL_EXT_device_query"));
    CHECK(!has_egl_extension("", "EGL_EXT_device_query"));

    /* Happy path: EGL_EXT_device_query + EGL_EXT_device_drm_render_node resolve renderD129. */
    mock_query_ok = EGL_TRUE;
    mock_device = (EGLDeviceEXT)0x1;
    mock_device_exts = "EGL_EXT_device_drm EGL_EXT_device_drm_render_node";
    mock_render_node = "/dev/dri/renderD129";
    resolve_render_node(display, "EGL_EXT_device_query EGL_EXT_platform_wayland",
                        mock_query_display_attrib, mock_query_device_string,
                        egl.render_node, sizeof(egl.render_node));
    CHECK(owe_egl_render_node(&egl) && strcmp(owe_egl_render_node(&egl), "/dev/dri/renderD129") == 0);

    /* Prefix-only client extension must not match EGL_EXT_device_query. */
    resolve_render_node(display, "EGL_EXT_device_query_name",
                        mock_query_display_attrib, mock_query_device_string,
                        egl.render_node, sizeof(egl.render_node));
    CHECK(owe_egl_render_node(&egl) == NULL);

    /* Missing function pointers must clear the render node. */
    resolve_render_node(display, "EGL_EXT_device_query",
                        NULL, mock_query_device_string,
                        egl.render_node, sizeof(egl.render_node));
    CHECK(owe_egl_render_node(&egl) == NULL);

    /* Failed device attribute query or EGL_NO_DEVICE_EXT yields NULL. */
    mock_query_ok = EGL_FALSE;
    resolve_render_node(display, "EGL_EXT_device_query",
                        mock_query_display_attrib, mock_query_device_string,
                        egl.render_node, sizeof(egl.render_node));
    CHECK(owe_egl_render_node(&egl) == NULL);

    mock_query_ok = EGL_TRUE;
    mock_device = EGL_NO_DEVICE_EXT;
    resolve_render_node(display, "EGL_EXT_device_query",
                        mock_query_display_attrib, mock_query_device_string,
                        egl.render_node, sizeof(egl.render_node));
    CHECK(owe_egl_render_node(&egl) == NULL);

    /* Software / non-render-node devices without EGL_EXT_device_drm_render_node yield NULL. */
    mock_device = (EGLDeviceEXT)0x1;
    mock_device_exts = "EGL_MESA_device_software";
    resolve_render_node(display, "EGL_EXT_device_query",
                        mock_query_display_attrib, mock_query_device_string,
                        egl.render_node, sizeof(egl.render_node));
    CHECK(owe_egl_render_node(&egl) == NULL);

    /* NULL or empty render node string yields NULL. */
    mock_device_exts = "EGL_EXT_device_drm_render_node";
    mock_render_node = NULL;
    resolve_render_node(display, "EGL_EXT_device_query",
                        mock_query_display_attrib, mock_query_device_string,
                        egl.render_node, sizeof(egl.render_node));
    CHECK(owe_egl_render_node(&egl) == NULL);

    mock_render_node = "";
    resolve_render_node(display, "EGL_EXT_device_query",
                        mock_query_display_attrib, mock_query_device_string,
                        egl.render_node, sizeof(egl.render_node));
    CHECK(owe_egl_render_node(&egl) == NULL);

    /* Truncated path must be discarded rather than returned partially. */
    mock_render_node = "/dev/dri/renderD129";
    resolve_render_node(display, "EGL_EXT_device_query",
                        mock_query_display_attrib, mock_query_device_string,
                        small_buf, sizeof(small_buf));
    CHECK(small_buf[0] == '\0');
    CHECK(owe_egl_render_node(NULL) == NULL);

    /* Real EGL display query must not fail or crash (software displays return empty). */
    query_render_node(display, egl.render_node, sizeof(egl.render_node));
    CHECK(egl.render_node[0] == '\0' || strncmp(egl.render_node, "/dev/dri/", 9) == 0);
    puts("EGL render node resolution passed");
}

int main(void) {
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (display == EGL_NO_DISPLAY || !eglInitialize(display, NULL, NULL)) return 77;
    check_render_node(display);
    check_api(display, false);
    check_api(display, true);
    CHECK(eglTerminate(display));
    eglReleaseThread();
    puts("EGL context reuse and output release passed");
}
