#include "egl.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <epoxy/gl.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <wayland-egl.h>

#include "log.h"
#include "wayland.h"

struct owe_gl_prog {
    GLuint prog;
    GLint pos_loc;
    GLint uv_loc;
    GLint tex_loc;
    GLint alpha_loc;
    GLint hdr_loc;
    GLint uv_offset_loc;
    GLint uv_scale_loc;
    GLuint vbo;
    GLuint vao;
    int ready;
};

struct owe_egl {
    EGLDisplay display;
    EGLContext context;
    EGLConfig config;
    /* 10 bits per color for HDR video. Its 2 bits of alpha are too few for a
     * fade, so everything else uses config. NULL when HDR cannot be shown. */
    EGLConfig hdr_config;
    EGLSurface current;
    struct owe_gl_prog blit;
    bool gles;
};

/* The shader bodies are valid GLSL 1.50 and GLSL ES 3.00. Texture coordinates
 * need highp, because mediump cannot address each texel of a 4K frame. */
static const char *glsl_header = "#version 150\n";
static const char *glsl_es_header = "#version 300 es\n"
                                    "precision highp float;\n";

static const char *vs_src = "in vec2 pos;\n"
                            "in vec2 uv;\n"
                            "out vec2 vuv;\n"
                            "void main() {\n"
                            "  vuv = uv;\n"
                            "  gl_Position = vec4(pos, 0.0, 1.0);\n"
                            "}\n";

static const char *fs_src = "in vec2 vuv;\n"
                            "uniform sampler2D tex;\n"
                            "uniform float alpha;\n"
                            "uniform vec2 uv_offset;\n"
                            "uniform vec2 uv_scale;\n"
                            "uniform bool hdr;\n"
                            "out vec4 frag;\n"
                            /* sRGB to BT.2020 PQ, with white at 203 cd/m2, where
                             * the compositor expects the white of a PQ surface. */
                            "vec3 pq(vec3 c) {\n"
                            "  c = mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)),\n"
                            "          vec3(greaterThan(c, vec3(0.04045))));\n"
                            "  c = mat3(0.6274, 0.0691, 0.0164, 0.3293, 0.9195, 0.0880,\n"
                            "           0.0433, 0.0114, 0.8956) * c;\n"
                            "  c = pow(c * 203.0 / 10000.0, vec3(0.1593017578125));\n"
                            "  return pow((0.8359375 + 18.8515625 * c) / (1.0 + 18.6875 * c),\n"
                            "             vec3(78.84375));\n"
                            "}\n"
                            "void main() {\n"
                            "  vec2 uv = vuv * uv_scale + uv_offset;\n"
                            "  vec4 c = texture(tex, uv);\n"
                            "  if (hdr) c.rgb = pq(c.rgb);\n"
                            "  float a = c.a * alpha;\n"
                            "  frag = vec4(c.rgb * a, a);\n"
                            "}\n";

static GLuint compile_shader(GLenum type, bool gles, const char *src) {
    GLuint sh = glCreateShader(type);
    GLint ok = 0;
    const char *srcs[] = { gles ? glsl_es_header : glsl_header, src };
    if (!sh) return 0;
    glShaderSource(sh, 2, srcs, NULL);
    glCompileShader(sh);
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        GLsizei n = 0;
        glGetShaderInfoLog(sh, sizeof(log) - 1, &n, log);
        log[n] = '\0';
        OWE_ERROR("shader compile failed: %s", log);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static int blit_init(struct owe_gl_prog *b, bool gles) {
    /* Image row 0 is the top row, which GL treats as v=0. Map v=0 to the top
     * of the quad (y=+1) so stills are not flipped vertically. */
    static const float verts[] = {
        -1.0f, -1.0f, 0.0f, 1.0f, 1.0f, -1.0f, 1.0f, 1.0f,
        -1.0f, 1.0f,  0.0f, 0.0f, 1.0f, 1.0f,  1.0f, 0.0f,
    };
    GLuint vs;
    GLuint fs;
    vs = compile_shader(GL_VERTEX_SHADER, gles, vs_src);
    fs = compile_shader(GL_FRAGMENT_SHADER, gles, fs_src);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return -1;
    }
    b->prog = glCreateProgram();
    if (!b->prog) {
        glDeleteShader(vs);
        glDeleteShader(fs);
        return -1;
    }
    glAttachShader(b->prog, vs);
    glAttachShader(b->prog, fs);
    glBindAttribLocation(b->prog, 0, "pos");
    glBindAttribLocation(b->prog, 1, "uv");
    glLinkProgram(b->prog);
    {
        GLint ok = 0;
        glGetProgramiv(b->prog, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[2048];
            GLsizei n = 0;
            glGetProgramInfoLog(b->prog, sizeof(log) - 1, &n, log);
            log[n] = '\0';
            OWE_ERROR("program link failed: %s", log);
            glDeleteShader(vs);
            glDeleteShader(fs);
            glDeleteProgram(b->prog);
            b->prog = 0;
            return -1;
        }
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    b->pos_loc = glGetAttribLocation(b->prog, "pos");
    b->uv_loc = glGetAttribLocation(b->prog, "uv");
    b->tex_loc = glGetUniformLocation(b->prog, "tex");
    b->alpha_loc = glGetUniformLocation(b->prog, "alpha");
    b->hdr_loc = glGetUniformLocation(b->prog, "hdr");
    b->uv_offset_loc = glGetUniformLocation(b->prog, "uv_offset");
    b->uv_scale_loc = glGetUniformLocation(b->prog, "uv_scale");
    glGenVertexArrays(1, &b->vao);
    glBindVertexArray(b->vao);
    glGenBuffers(1, &b->vbo);
    glBindBuffer(GL_ARRAY_BUFFER, b->vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (void *)(2 * sizeof(float)));
    b->ready = 1;
    return 0;
}

/* The config of HDR surfaces, or NULL. The context has to work with both
 * configs, which only one made without a config does. */
static EGLConfig find_hdr_config(EGLDisplay display, bool gles) {
    const EGLint attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, gles ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_BIT,
        EGL_RED_SIZE, 10, EGL_GREEN_SIZE, 10, EGL_BLUE_SIZE, 10, EGL_ALPHA_SIZE, 2, EGL_NONE,
    };
    EGLConfig config = NULL;
    EGLint count = 0;
    const char *extensions = eglQueryString(display, EGL_EXTENSIONS);
    if (!extensions || !strstr(extensions, "EGL_KHR_no_config_context")) return NULL;
    return eglChooseConfig(display, attribs, &config, 1, &count) && count ? config : NULL;
}

/* Create a desktop OpenGL 3.2 or later context, or an OpenGL ES 3.0 or later
 * context when gles is set. Logs why the API is not available. */
static bool create_context(struct owe_egl *e, bool gles, bool hdr) {
    const char *api = gles ? "OpenGL ES" : "OpenGL";
    EGLint ncfg = 0;
    EGLint cfg_attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, gles ? EGL_OPENGL_ES3_BIT : EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
    };
    static const EGLint gl_versions[][2] = {
        { 4, 6 }, { 4, 5 }, { 4, 4 }, { 4, 3 }, { 4, 2 }, { 4, 1 }, { 4, 0 },
        { 3, 3 }, { 3, 2 }, { 0, 0 },
    };
    /* EGL returns the newest OpenGL ES version that is compatible with 3.0. */
    static const EGLint es_versions[][2] = { { 3, 0 }, { 0, 0 } };
    const EGLint (*versions)[2] = gles ? es_versions : gl_versions;
    size_t vi;
    if (!eglBindAPI(gles ? EGL_OPENGL_ES_API : EGL_OPENGL_API)) {
        OWE_WARN("eglBindAPI %s failed: 0x%x", api, eglGetError());
        return false;
    }
    if (!eglChooseConfig(e->display, cfg_attribs, &e->config, 1, &ncfg) || ncfg < 1) {
        OWE_WARN("eglChooseConfig %s failed: 0x%x, matches=%d", api, eglGetError(), ncfg);
        return false;
    }
    if (hdr) e->hdr_config = find_hdr_config(e->display, gles);
    e->context = EGL_NO_CONTEXT;
    for (vi = 0; versions[vi][0] > 0; vi++) {
        EGLint ctx_attribs[] = {
            EGL_CONTEXT_MAJOR_VERSION, versions[vi][0],
            EGL_CONTEXT_MINOR_VERSION, versions[vi][1],
            EGL_NONE,
        };
        e->context = eglCreateContext(e->display, e->hdr_config ? EGL_NO_CONFIG_KHR : e->config,
                                      EGL_NO_CONTEXT, ctx_attribs);
        if (e->context != EGL_NO_CONTEXT) {
            e->gles = gles;
            return true;
        }
    }
    OWE_WARN("eglCreateContext %s failed: 0x%x", api, eglGetError());
    return false;
}

struct owe_egl *owe_egl_new(struct owe_wayland *wl) {
    struct owe_egl *e;
    struct wl_display *dpy;
    EGLint major = 0;
    EGLint minor = 0;
    if (!wl) {
        return NULL;
    }
    dpy = owe_wayland_display(wl);
    if (!dpy) {
        return NULL;
    }
    e = calloc(1, sizeof(*e));
    if (!e) {
        return NULL;
    }
    e->display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, dpy, NULL);
    if (e->display == EGL_NO_DISPLAY) {
        OWE_ERROR("eglGetPlatformDisplay failed: 0x%x", eglGetError());
        free(e);
        return NULL;
    }
    if (!eglInitialize(e->display, &major, &minor)) {
        OWE_ERROR("eglInitialize failed: 0x%x", eglGetError());
        free(e);
        return NULL;
    }
    const char *vendor = eglQueryString(e->display, EGL_VENDOR);
    OWE_INFO("EGL vendor=%s version=%d.%d", vendor ? vendor : "unknown", major, minor);
    /* Drivers on ARM SoCs, such as Raspberry Pi V3D and Mali on Panfrost, can
     * expose desktop OpenGL below 3.2 or only OpenGL ES. */
    bool hdr = owe_wayland_hdr_supported(wl);
    if (!create_context(e, false, hdr) && !create_context(e, true, hdr)) {
        OWE_ERROR("no OpenGL 3.2 or OpenGL ES 3.0 context is available");
        eglTerminate(e->display);
        free(e);
        return NULL;
    }
    if (!eglMakeCurrent(e->display, EGL_NO_SURFACE, EGL_NO_SURFACE, e->context)) {
        OWE_ERROR("eglMakeCurrent without a surface failed: 0x%x", eglGetError());
        eglDestroyContext(e->display, e->context);
        eglTerminate(e->display);
        free(e);
        return NULL;
    }
    const char *gl_vendor = (const char *)glGetString(GL_VENDOR);
    const char *gl_renderer = (const char *)glGetString(GL_RENDERER);
    const char *gl_version = (const char *)glGetString(GL_VERSION);
    OWE_INFO("OpenGL vendor=%s renderer=%s version=%s", gl_vendor ? gl_vendor : "unknown",
             gl_renderer ? gl_renderer : "unknown", gl_version ? gl_version : "unknown");
    if (e->hdr_config) OWE_INFO("HDR video can be shown as HDR");
    return e;
}

void owe_egl_free(struct owe_egl *egl) {
    if (!egl) {
        return;
    }
    owe_egl_make_current(egl);
    if (egl->blit.ready) {
        glDeleteBuffers(1, &egl->blit.vbo);
        glDeleteVertexArrays(1, &egl->blit.vao);
        glDeleteProgram(egl->blit.prog);
    }
    /* EGL defers deletion while a context remains current on a thread. */
    eglMakeCurrent(egl->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (egl->context != EGL_NO_CONTEXT) {
        eglDestroyContext(egl->display, egl->context);
    }
    if (egl->display != EGL_NO_DISPLAY) {
        eglTerminate(egl->display);
    }
    eglReleaseThread();
    free(egl);
}

int owe_egl_make_current(struct owe_egl *egl) {
    if (!egl) {
        return -1;
    }
    if (eglGetCurrentContext() == egl->context) return 0;
    if (eglMakeCurrent(egl->display, EGL_NO_SURFACE, EGL_NO_SURFACE, egl->context)) {
        egl->current = EGL_NO_SURFACE;
        return 0;
    }
    return -1;
}

void *owe_egl_display(struct owe_egl *egl) {
    return egl ? egl->display : NULL;
}

void *owe_egl_context(struct owe_egl *egl) {
    return egl ? egl->context : NULL;
}

void *owe_egl_config(struct owe_egl *egl) {
    return egl ? egl->config : NULL;
}

static EGLSurface create_window_surface(struct owe_egl *egl, void *egl_window, EGLConfig config) {
    EGLSurface s;
    if (!egl || !egl_window) {
        return NULL;
    }
    s = eglCreateWindowSurface(egl->display, config, (EGLNativeWindowType)egl_window, NULL);
    if (s == EGL_NO_SURFACE) {
        OWE_ERROR("eglCreateWindowSurface failed: 0x%x", eglGetError());
        return NULL;
    }
    return s;
}

void *owe_egl_create_window_surface(struct owe_egl *egl, void *egl_window) {
    return egl ? create_window_surface(egl, egl_window, egl->config) : NULL;
}

bool owe_egl_hdr(struct owe_egl *egl) {
    return egl && egl->hdr_config;
}

bool owe_egl_set_output_hdr(struct owe_egl *egl, struct owe_output *out, bool hdr) {
    if (!out->egl_surface || out->hdr == hdr) return out->egl_surface != NULL;
    owe_egl_destroy_output(egl, out);
    out->egl_surface = create_window_surface(egl, out->egl_window,
                                             hdr ? egl->hdr_config : egl->config);
    out->hdr = hdr;
    if (out->egl_surface) {
        OWE_INFO("output %s HDR %s", out->name, hdr ? "on" : "off");
        return true;
    }
    if (hdr) {
        egl->hdr_config = NULL;
        out->egl_surface = owe_egl_create_window_surface(egl, out->egl_window);
        out->hdr = false;
    }
    return false;
}

void owe_egl_destroy_output(struct owe_egl *egl, struct owe_output *out) {
    if (!egl || !out) {
        return;
    }
    if (out->egl_surface) {
        if (eglGetCurrentSurface(EGL_DRAW) == (EGLSurface)out->egl_surface) {
            if (!eglMakeCurrent(egl->display, EGL_NO_SURFACE, EGL_NO_SURFACE, egl->context)) {
                OWE_ERROR("cannot release output surface: 0x%x", eglGetError());
            }
            egl->current = EGL_NO_SURFACE;
        }
        eglDestroySurface(egl->display, (EGLSurface)out->egl_surface);
        out->egl_surface = NULL;
    }
    out->swap_interval_set = 0;
}

int owe_egl_prepare_output(struct owe_egl *egl, struct owe_output *out) {
    int w;
    int h;
    if (!egl || !out || !out->egl_surface) {
        return -1;
    }
    /* Resize the window before making the surface current when output size or
     * scale changes after initial creation. */
    owe_output_buffer_size(out, &w, &h);
    if (out->egl_window && w > 0 && h > 0 && (out->egl_w != w || out->egl_h != h)) {
        wl_egl_window_resize((struct wl_egl_window *)out->egl_window, w, h, 0, 0);
        out->egl_w = w;
        out->egl_h = h;
    }
    if (egl->current != (EGLSurface)out->egl_surface) {
        if (!eglMakeCurrent(egl->display, (EGLSurface)out->egl_surface,
                            (EGLSurface)out->egl_surface, egl->context)) {
            OWE_ERROR("eglMakeCurrent failed: 0x%x", eglGetError());
            return -1;
        }
        egl->current = (EGLSurface)out->egl_surface;
        /* The renderer paces swaps with wl_surface.frame callbacks and libmpv
         * updates. Leaving EGL's default swap interval at 1 lets egl-wayland2
         * arm wp_fifo_v1/wp_presentation and block indefinitely inside
         * eglSwapBuffers on occluded or non-presented surfaces, stalling IPC
         * and shutdown. */
        if (!out->swap_interval_set) {
            if (!eglSwapInterval(egl->display, 0)) {
                OWE_WARN("eglSwapInterval(0) failed: 0x%x", eglGetError());
            }
            out->swap_interval_set = 1;
        }
        /* The context is first made current without a surface, which leaves the
         * default framebuffer's draw and read buffers at GL_NONE. NVIDIA keeps
         * that once a window surface is bound, so every frame would be dropped. */
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (egl->gles) {
            /* OpenGL ES has no glDrawBuffer. Its default framebuffer takes
             * GL_BACK through glDrawBuffers. */
            const GLenum back = GL_BACK;
            glDrawBuffers(1, &back);
        } else {
            glDrawBuffer(GL_BACK);
        }
        glReadBuffer(GL_BACK);
    }
    if (!egl->blit.ready && blit_init(&egl->blit, egl->gles) != 0) return -1;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    return 0;
}

int owe_egl_swap_output(struct owe_egl *egl, struct owe_output *out) {
    if (!egl || !out || !out->egl_surface) {
        return -1;
    }
    if (!eglSwapBuffers(egl->display, (EGLSurface)out->egl_surface)) {
        OWE_ERROR("eglSwapBuffers failed for %s: 0x%x", out->name, eglGetError());
        return -1;
    }
    return 0;
}

void owe_egl_clear_output(struct owe_egl *egl, struct owe_output *out, float r, float g, float b,
                          float a) {
    if (owe_egl_prepare_output(egl, out) != 0) {
        return;
    }
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT);
}

unsigned int owe_egl_tex_from_rgba(struct owe_egl *egl, const uint8_t *rgba, int w, int h) {
    GLuint tex = 0;
    if (!egl || !rgba || w <= 0 || h <= 0) {
        return 0;
    }
    GLint max_size = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_size);
    if (w > max_size || h > max_size) {
        OWE_ERROR("Image exceeds the texture size limit: %dx%d, limit %d", w, h, max_size);
        return 0;
    }
    /* Clear prior errors and reset unpack state that libmpv may have changed. */
    while (glGetError() != GL_NO_ERROR) {}
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    GLenum error = glGetError();
    if (error != GL_NO_ERROR) {
        OWE_ERROR("Texture upload failed: 0x%x", error);
        glDeleteTextures(1, &tex);
        return 0;
    }
    return tex;
}

void owe_egl_tex_free(struct owe_egl *egl, unsigned int tex) {
    GLuint t = tex;
    (void)egl;
    if (t) {
        glDeleteTextures(1, &t);
    }
}

void owe_egl_draw_texture(struct owe_egl *egl, struct owe_output *out, unsigned int tex,
                          float alpha, int tex_w, int tex_h) {
    struct owe_gl_prog *b;
    int out_w;
    int out_h;
    float src_aspect;
    float dst_aspect;
    float scale_u = 1.0f;
    float scale_v = 1.0f;
    float off_u = 0.0f;
    float off_v = 0.0f;
    if (!egl || !out || !tex) {
        return;
    }
    if (owe_egl_prepare_output(egl, out) != 0) {
        return;
    }
    owe_output_buffer_size(out, &out_w, &out_h);
    if (tex_w > 0 && tex_h > 0 && out_w > 0 && out_h > 0) {
        src_aspect = (float)tex_w / (float)tex_h;
        dst_aspect = (float)out_w / (float)out_h;
        if (dst_aspect > src_aspect) {
            scale_v = src_aspect / dst_aspect;
        } else {
            scale_u = dst_aspect / src_aspect;
        }
        off_u = (1.0f - scale_u) * 0.5f;
        off_v = (1.0f - scale_v) * 0.5f;
    }
    b = &egl->blit;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glUseProgram(b->prog);
    glActiveTexture(GL_TEXTURE0);
    if (egl->gles || epoxy_gl_version() >= 33) {
        glBindSampler(0, 0);
    }
    glBindTexture(GL_TEXTURE_2D, tex);
    glUniform1i(b->tex_loc, 0);
    glUniform1f(b->alpha_loc, alpha);
    glUniform1i(b->hdr_loc, out->hdr);
    glUniform2f(b->uv_offset_loc, off_u, off_v);
    glUniform2f(b->uv_scale_loc, scale_u, scale_v);
    glBindVertexArray(b->vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glUseProgram(0);
}

/* Draw over what is already in the framebuffer with premultiplied alpha, so a
 * fading still can blend into the video below it. Never clears. */
void owe_egl_draw_texture_overlay(struct owe_egl *egl, struct owe_output *out, unsigned int tex,
                                  float alpha, int tex_w, int tex_h) {
    struct owe_gl_prog *b;
    int out_w;
    int out_h;
    float src_aspect;
    float dst_aspect;
    float scale_u = 1.0f;
    float scale_v = 1.0f;
    float off_u = 0.0f;
    float off_v = 0.0f;
    if (!egl || !out || !tex || alpha <= 0.0f) {
        return;
    }
    if (owe_egl_prepare_output(egl, out) != 0) {
        return;
    }
    owe_output_buffer_size(out, &out_w, &out_h);
    if (tex_w > 0 && tex_h > 0 && out_w > 0 && out_h > 0) {
        src_aspect = (float)tex_w / (float)tex_h;
        dst_aspect = (float)out_w / (float)out_h;
        if (dst_aspect > src_aspect) {
            scale_v = src_aspect / dst_aspect;
        } else {
            scale_u = dst_aspect / src_aspect;
        }
        off_u = (1.0f - scale_u) * 0.5f;
        off_v = (1.0f - scale_v) * 0.5f;
    }
    b = &egl->blit;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(b->prog);
    glActiveTexture(GL_TEXTURE0);
    if (egl->gles || epoxy_gl_version() >= 33) {
        glBindSampler(0, 0);
    }
    glBindTexture(GL_TEXTURE_2D, tex);
    glUniform1i(b->tex_loc, 0);
    glUniform1f(b->alpha_loc, alpha);
    glUniform1i(b->hdr_loc, out->hdr);
    glUniform2f(b->uv_offset_loc, off_u, off_v);
    glUniform2f(b->uv_scale_loc, scale_u, scale_v);
    glBindVertexArray(b->vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glUseProgram(0);
    glDisable(GL_BLEND);
}
