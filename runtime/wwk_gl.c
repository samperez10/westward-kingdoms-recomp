/* OpenGL 1.x / GLU / WGL bridge for Westward Kingdoms (Torque Game Engine).
 *
 * Host build (Linux/Termux): Mesa surfaceless EGL + OpenGL Compatibility Profile
 *   into an offscreen 800x600 FBO with selective readback for PNG/golden tests.
 * Android build (ARM64): statically linked gl4es (GL 1.x -> GLES2) rendering into
 *   an on-GPU FBO texture composited directly onto ANativeWindow (zero glReadPixels!).
 *
 * All x86 stdcall float (4-byte) and double (8-byte / 2 stack slots) parameters
 * are explicitly marshalled for AAPCS64/x86_64 correctness, stdcall decorations
 * (_glFoo@N) are stripped once at thunk registration, and handlers are dispatched
 * in O(1) via cached WWThunkEntry.fn pointers.
 */
#define _GNU_SOURCE
#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES 1
#endif
#include "wwk_host.h"
#include "wwk_gl_arity.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#ifndef WW_ANDROID_APP
#include <dlfcn.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#else
#include <GL/gl.h>
#include <GL/glext.h>
extern void wwk_android_gl_ensure_context(void);
extern void wwk_android_gl_ensure_fbo(int w, int h);
extern void wwk_android_gl_swap_buffers(WWProcess* p);
extern void wwk_android_gl_bind_game_fbo(void);
#endif

#ifndef GL_DEPTH_STENCIL_ATTACHMENT_EXT
#define GL_DEPTH_STENCIL_ATTACHMENT_EXT 0x821A
#endif
#ifndef GL_DEPTH24_STENCIL8_EXT
#define GL_DEPTH24_STENCIL8_EXT 0x88F0
#endif

#define WWK_GL_W 800
#define WWK_GL_H 600

#ifndef WW_ANDROID_APP
static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static GLuint g_fbo, g_color, g_depth;
static bool g_ready;
static int g_gl_w = WWK_GL_W;
static int g_gl_h = WWK_GL_H;
static uint32_t* g_frame;
static uint8_t* g_raw_read;
#else
static bool g_ready;
static int g_gl_w = WWK_GL_W;
static int g_gl_h = WWK_GL_H;
#endif

static uint32_t g_string_cache[16];
static GLenum g_string_enum[16];
static unsigned g_string_count;
static uint32_t g_ext_str_va;
static int g_swap_interval = 1;

static inline void* guest_ptr(const CpuContext* c, uint32_t va) {
    return va ? (void*)(c->mem + va) : NULL;
}

static uint64_t gl_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

/* Strip stdcall decorations: "_glAccum@8" -> "glAccum" */
static void strip_gl_name(const char* sym, char* out, size_t cap) {
    if (!sym) { out[0] = '\0'; return; }
    const char* s = (sym[0] == '_') ? sym + 1 : sym;
    const char* at = strchr(s, '@');
    size_t len = at ? (size_t)(at - s) : strlen(s);
    if (len >= cap) len = cap - 1;
    memcpy(out, s, len);
    out[len] = '\0';
}

static unsigned gl_arity_lookup(const char* clean_name) {
    const unsigned n = (unsigned)(sizeof(k_wwk_gl_arity) / sizeof(k_wwk_gl_arity[0]));
    unsigned lo = 0, hi = n;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        int cmp = strcmp(clean_name, k_wwk_gl_arity[mid].name);
        if (cmp == 0) return k_wwk_gl_arity[mid].nargs;
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    return 0xFFFFu;
}

/* ---- Context Lifecycle --------------------------------------------- */

#ifndef WW_ANDROID_APP
static void gl_resize_fbo(int w, int h) {
    if (!g_ready || w < 64 || h < 64 || w > 2048 || h > 2048) return;
    if (w == g_gl_w && h == g_gl_h && g_frame && g_raw_read) return;
    g_gl_w = w;
    g_gl_h = h;
    glBindTexture(GL_TEXTURE_2D, g_color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_gl_w, g_gl_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, g_depth);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_DEPTH24_STENCIL8_EXT, g_gl_w, g_gl_h);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, g_fbo);
    free(g_frame);
    free(g_raw_read);
    g_frame = (uint32_t*)malloc((size_t)g_gl_w * (size_t)g_gl_h * 4u);
    g_raw_read = (uint8_t*)malloc((size_t)g_gl_w * (size_t)g_gl_h * 4u);
    fprintf(stderr, "[GL] Resized host FBO -> %dx%d\n", g_gl_w, g_gl_h);
}
#endif

static bool gl_context_up(void) {
#ifdef WW_ANDROID_APP
    wwk_android_gl_ensure_context();
    g_ready = true;
    return true;
#else
    if (g_ready) return true;
    PFNEGLGETPLATFORMDISPLAYEXTPROC getp =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    g_dpy = getp ? getp(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL)
                 : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_dpy == EGL_NO_DISPLAY) return false;
    EGLint maj, min;
    if (!eglInitialize(g_dpy, &maj, &min)) return false;
    EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg;
    EGLint n = 0;
    if (!eglChooseConfig(g_dpy, cfg_attrs, &cfg, 1, &n) || n < 1) return false;
    if (!eglBindAPI(EGL_OPENGL_API)) return false;
    EGLint ctx_attrs[] = { EGL_CONTEXT_MAJOR_VERSION, 2, EGL_CONTEXT_MINOR_VERSION, 1, EGL_NONE };
    g_ctx = eglCreateContext(g_dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (g_ctx == EGL_NO_CONTEXT) return false;
    if (!eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, g_ctx)) return false;

    glGenTextures(1, &g_color);
    glBindTexture(GL_TEXTURE_2D, g_color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, WWK_GL_W, WWK_GL_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenRenderbuffersEXT(1, &g_depth);
    glBindRenderbufferEXT(GL_RENDERBUFFER_EXT, g_depth);
    glRenderbufferStorageEXT(GL_RENDERBUFFER_EXT, GL_DEPTH24_STENCIL8_EXT, WWK_GL_W, WWK_GL_H);
    glGenFramebuffersEXT(1, &g_fbo);
    glBindFramebufferEXT(GL_FRAMEBUFFER_EXT, g_fbo);
    glFramebufferTexture2DEXT(GL_FRAMEBUFFER_EXT, GL_COLOR_ATTACHMENT0_EXT, GL_TEXTURE_2D, g_color, 0);
    glFramebufferRenderbufferEXT(GL_FRAMEBUFFER_EXT, GL_DEPTH_STENCIL_ATTACHMENT_EXT,
                                 GL_RENDERBUFFER_EXT, g_depth);
    if (glCheckFramebufferStatusEXT(GL_FRAMEBUFFER_EXT) != GL_FRAMEBUFFER_COMPLETE_EXT) return false;
    glViewport(0, 0, g_gl_w, g_gl_h);
    g_frame = (uint32_t*)malloc((size_t)g_gl_w * (size_t)g_gl_h * 4u);
    g_raw_read = (uint8_t*)malloc((size_t)g_gl_w * (size_t)g_gl_h * 4u);
    g_ready = true;
    fprintf(stderr, "[GL] %s | %s | FBO %dx%d\n",
            (const char*)glGetString(GL_VERSION), (const char*)glGetString(GL_RENDERER),
            g_gl_w, g_gl_h);
    return true;
#endif
}

void wwk_gl_init(WWProcess* p) {
    (void)p;
    g_string_count = 0;
    g_ext_str_va = 0;
    gl_context_up();
}

void wwk_gl_shutdown(WWProcess* p) {
    (void)p;
#ifndef WW_ANDROID_APP
    if (g_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_dpy, g_ctx);
        eglTerminate(g_dpy);
        g_dpy = EGL_NO_DISPLAY;
        g_ctx = EGL_NO_CONTEXT;
    }
#endif
    g_ready = false;
    g_gl_w = WWK_GL_W;
    g_gl_h = WWK_GL_H;
    g_string_count = 0;
    g_ext_str_va = 0;
}

void wwk_gl_present(WWProcess* p) {
    if (!g_ready) gl_context_up();
    p->frame_count++;
    p->frame_presented = true;
    if (atomic_load(&p->boot_stage) < 4) atomic_store(&p->boot_stage, 4);

    // FPS measurement (rolling 500 ms window)
    p->fps_window_frames++;
    uint64_t now = gl_mono_us();
    uint64_t dt = now - p->fps_window_start_us;
    if (dt >= 500000ull) {
        int fps10 = (int)((uint64_t)p->fps_window_frames * 10000000ull / dt);
        atomic_store(&p->fps_x10, fps10);
        p->fps_window_frames = 0;
        p->fps_window_start_us = now;
    }

#ifdef WW_ANDROID_APP
    wwk_android_gl_swap_buffers(p);
    wwk_hooks_tick(p);
    // Wait until GuiCanvas is live and past the initial black fade-in frames so
    // the startup splash cross-fades cleanly into a visible frame (no black flash).
    if (!p->first_nonblack_presented && p->root_gui_name[0] != '\0' && p->frame_count >= 15) {
        p->first_nonblack_presented = true;
        atomic_store(&p->boot_stage, 5);
    }
#else
    if (g_ready && p->on_present) {
        bool do_rb = !p->headless_no_readback && g_frame && g_raw_read &&
                     (!p->want_readback || p->want_readback(p->cb_user, p->frame_count));
        if (do_rb) {
            glFinish();
            glReadPixels(0, 0, g_gl_w, g_gl_h, GL_RGBA, GL_UNSIGNED_BYTE, g_raw_read);
            for (int y = 0; y < g_gl_h; y++) {
                const uint8_t* src = g_raw_read + (size_t)(g_gl_h - 1 - y) * (size_t)g_gl_w * 4u;
                uint8_t* dst = (uint8_t*)(g_frame + (size_t)y * (size_t)g_gl_w);
                for (int x = 0; x < g_gl_w; x++) {
                    dst[x * 4 + 0] = src[x * 4 + 0];
                    dst[x * 4 + 1] = src[x * 4 + 1];
                    dst[x * 4 + 2] = src[x * 4 + 2];
                    dst[x * 4 + 3] = 0xFF;
                }
            }
            p->on_present(p->cb_user, g_frame, g_gl_w, g_gl_h);
        } else {
            p->on_present(p->cb_user, NULL, g_gl_w, g_gl_h);
        }
    }
    wwk_hooks_tick(p);
#endif

    if (atomic_load(&p->quit_requested) || (p->max_frames > 0 && p->frame_count >= p->max_frames)) {
        wwk_exit_unwind(p, 0);
    }
}

/* ---- Pure-C GLU Implementation (zero external libGLU dependency) --- */

static void glu_make_perspective(double fovy_deg, double aspect, double znear, double zfar) {
    double rad = fovy_deg * (3.14159265358979323846 / 360.0);
    double sine = sin(rad);
    double dz = zfar - znear;
    if (dz == 0.0 || sine == 0.0 || aspect == 0.0) return;
    double cot = cos(rad) / sine;
    GLfloat m[16] = {0};
    m[0]  = (GLfloat)(cot / aspect);
    m[5]  = (GLfloat)cot;
    m[10] = (GLfloat)(-(zfar + znear) / dz);
    m[11] = -1.0f;
    m[14] = (GLfloat)(-2.0 * znear * zfar / dz);
    glMultMatrixf(m);
}

static void glu_make_lookat(double ex, double ey, double ez,
                            double cx, double cy, double cz,
                            double ux, double uy, double uz) {
    double fx = cx - ex, fy = cy - ey, fz = cz - ez;
    double fl = sqrt(fx * fx + fy * fy + fz * fz);
    if (fl > 0.0) { fx /= fl; fy /= fl; fz /= fl; }
    double sx = fy * uz - fz * uy;
    double sy = fz * ux - fx * uz;
    double sz = fx * uy - fy * ux;
    double sl = sqrt(sx * sx + sy * sy + sz * sz);
    if (sl > 0.0) { sx /= sl; sy /= sl; sz /= sl; }
    double u2x = sy * fz - sz * fy;
    double u2y = sz * fx - sx * fz;
    double u2z = sx * fy - sy * fx;
    GLfloat m[16] = {
        (GLfloat)sx,  (GLfloat)u2x, (GLfloat)-fx, 0.0f,
        (GLfloat)sy,  (GLfloat)u2y, (GLfloat)-fy, 0.0f,
        (GLfloat)sz,  (GLfloat)u2z, (GLfloat)-fz, 0.0f,
        0.0f,         0.0f,         0.0f,         1.0f
    };
    glMultMatrixf(m);
    glTranslatef((GLfloat)-ex, (GLfloat)-ey, (GLfloat)-ez);
}

static int glu_channels_for_format(GLenum fmt) {
    switch (fmt) {
        case GL_ALPHA:
        case GL_LUMINANCE:
        case GL_RED:
        case GL_GREEN:
        case GL_BLUE: return 1;
        case GL_LUMINANCE_ALPHA: return 2;
        case GL_RGB:
#ifdef GL_BGR_EXT
        case GL_BGR_EXT:
#endif
            return 3;
        case GL_RGBA:
#ifdef GL_BGRA_EXT
        case GL_BGRA_EXT:
#endif
            return 4;
        default: return 4;
    }
}

static int glu_build_2d_mipmaps(GLenum target, GLint internal_fmt, GLsizei w, GLsizei h,
                                GLenum fmt, GLenum type, const void* data) {
    if (!data || w <= 0 || h <= 0) return 0;
#ifdef WW_ANDROID_APP
    // On Android (gl4es + LIBGL_MIPMAP=1), upload base level once and only invoke hardware
    // glGenerateMipmap on POT RGB/RGBA textures (GLES2 forbids NPOT mipmap generation!).
    glTexImage2D(target, 0, internal_fmt, w, h, 0, fmt, type, data);
    bool is_pot = (w > 0 && h > 0 && (w & (w - 1)) == 0 && (h & (h - 1)) == 0);
    if (is_pot && (fmt == GL_RGB || fmt == GL_RGBA)) {
        glGenerateMipmap(target);
    }
    return 0;
#else
    if (type != GL_UNSIGNED_BYTE) {
        glTexImage2D(target, 0, internal_fmt, w, h, 0, fmt, type, data);
        return 0;
    }
    int ch = glu_channels_for_format(fmt);
    int cur_w = w, cur_h = h;
    uint8_t* cur = (uint8_t*)malloc((size_t)cur_w * (size_t)cur_h * (size_t)ch);
    if (!cur) return 100902; // GLU_OUT_OF_MEMORY
    memcpy(cur, data, (size_t)cur_w * (size_t)cur_h * (size_t)ch);

    int level = 0;
    for (;;) {
        glTexImage2D(target, level, internal_fmt, cur_w, cur_h, 0, fmt, GL_UNSIGNED_BYTE, cur);
        if (cur_w == 1 && cur_h == 1) break;
        int nw = cur_w > 1 ? cur_w / 2 : 1;
        int nh = cur_h > 1 ? cur_h / 2 : 1;
        uint8_t* nxt = (uint8_t*)malloc((size_t)nw * (size_t)nh * (size_t)ch);
        if (!nxt) break;
        for (int y = 0; y < nh; y++) {
            int sy0 = y * 2;
            int sy1 = (sy0 + 1 < cur_h) ? sy0 + 1 : sy0;
            for (int x = 0; x < nw; x++) {
                int sx0 = x * 2;
                int sx1 = (sx0 + 1 < cur_w) ? sx0 + 1 : sx0;
                const uint8_t* p00 = cur + ((size_t)sy0 * (size_t)cur_w + (size_t)sx0) * (size_t)ch;
                const uint8_t* p10 = cur + ((size_t)sy0 * (size_t)cur_w + (size_t)sx1) * (size_t)ch;
                const uint8_t* p01 = cur + ((size_t)sy1 * (size_t)cur_w + (size_t)sx0) * (size_t)ch;
                const uint8_t* p11 = cur + ((size_t)sy1 * (size_t)cur_w + (size_t)sx1) * (size_t)ch;
                uint8_t* d = nxt + ((size_t)y * (size_t)nw + (size_t)x) * (size_t)ch;
                for (int k = 0; k < ch; k++) {
                    d[k] = (uint8_t)(((unsigned)p00[k] + p10[k] + p01[k] + p11[k] + 2u) >> 2);
                }
            }
        }
        free(cur);
        cur = nxt;
        cur_w = nw;
        cur_h = nh;
        level++;
    }
    free(cur);
    return 0;
#endif
}

static int glu_scale_image(GLenum fmt, GLsizei win, GLsizei hin, GLenum tin, const void* datain,
                           GLsizei wout, GLsizei hout, GLenum tout, void* dataout) {
    if (!datain || !dataout || win <= 0 || hin <= 0 || wout <= 0 || hout <= 0) return 0;
    if (tin != GL_UNSIGNED_BYTE || tout != GL_UNSIGNED_BYTE) return 0;
    int ch = glu_channels_for_format(fmt);
    const uint8_t* src = (const uint8_t*)datain;
    uint8_t* dst = (uint8_t*)dataout;
    for (int y = 0; y < hout; y++) {
        int sy = (int)((int64_t)y * hin / hout);
        for (int x = 0; x < wout; x++) {
            int sx = (int)((int64_t)x * win / wout);
            memcpy(dst + ((size_t)y * (size_t)wout + (size_t)x) * (size_t)ch,
                   src + ((size_t)sy * (size_t)win + (size_t)sx) * (size_t)ch, (size_t)ch);
        }
    }
    return 0;
}

/* ---- GL / GLU / WGL Wrappers (WWThunkHandler signature) ------------ */

#define GL_FN(nm) static void nm(WWProcess* p)
#define C (&p->cpu)
#define A(i) ((GLenum)arg_u32(C, i))
#define I(i) ((GLint)arg_u32(C, i))
#define U(i) ((GLuint)arg_u32(C, i))
#define Z(i) ((GLsizei)arg_u32(C, i))
#define F(i) (arg_f32(C, i))
#define D(i) (arg_f64(C, i))
#define P(i) (guest_ptr(C, arg_u32(C, i)))
#define RET(n) ret_stdcall(C, (n), 0u)
#define RETV(n, v) ret_stdcall(C, (n), (uint32_t)(v))

/* Vertex / Primitive / Immediate Mode */
GL_FN(w_glBegin)       { glBegin(A(0)); RET(1); }
GL_FN(w_glEnd)         { glEnd(); RET(0); }
GL_FN(w_glVertex2f)    { glVertex2f(F(0), F(1)); RET(2); }
GL_FN(w_glVertex2i)    { glVertex2i(I(0), I(1)); RET(2); }
GL_FN(w_glVertex2d)    { glVertex2d(D(0), D(2)); RET(4); }
GL_FN(w_glVertex2fv)   { glVertex2fv((const GLfloat*)P(0)); RET(1); }
GL_FN(w_glVertex2iv)   { glVertex2iv((const GLint*)P(0)); RET(1); }
GL_FN(w_glVertex3f)    { glVertex3f(F(0), F(1), F(2)); RET(3); }
GL_FN(w_glVertex3i)    { glVertex3i(I(0), I(1), I(2)); RET(3); }
GL_FN(w_glVertex3d)    { glVertex3d(D(0), D(2), D(4)); RET(6); }
GL_FN(w_glVertex3fv)   { glVertex3fv((const GLfloat*)P(0)); RET(1); }
GL_FN(w_glVertex3iv)   { glVertex3iv((const GLint*)P(0)); RET(1); }
GL_FN(w_glVertex4f)    { glVertex4f(F(0), F(1), F(2), F(3)); RET(4); }
GL_FN(w_glVertex4fv)   { glVertex4fv((const GLfloat*)P(0)); RET(1); }

GL_FN(w_glColor3f)     { glColor3f(F(0), F(1), F(2)); RET(3); }
GL_FN(w_glColor3fv)    { glColor3fv((const GLfloat*)P(0)); RET(1); }
GL_FN(w_glColor3ub)    { glColor3ub((GLubyte)U(0), (GLubyte)U(1), (GLubyte)U(2)); RET(3); }
GL_FN(w_glColor3ubv)   { glColor3ubv((const GLubyte*)P(0)); RET(1); }
GL_FN(w_glColor3d)     { glColor3d(D(0), D(2), D(4)); RET(6); }
GL_FN(w_glColor4f)     { glColor4f(F(0), F(1), F(2), F(3)); RET(4); }
GL_FN(w_glColor4fv)    { glColor4fv((const GLfloat*)P(0)); RET(1); }
GL_FN(w_glColor4ub)    { glColor4ub((GLubyte)U(0), (GLubyte)U(1), (GLubyte)U(2), (GLubyte)U(3)); RET(4); }
GL_FN(w_glColor4ubv)   { glColor4ubv((const GLubyte*)P(0)); RET(1); }
GL_FN(w_glColor4d)     { glColor4d(D(0), D(2), D(4), D(6)); RET(8); }

GL_FN(w_glNormal3f)    { glNormal3f(F(0), F(1), F(2)); RET(3); }
GL_FN(w_glNormal3fv)   { glNormal3fv((const GLfloat*)P(0)); RET(1); }
GL_FN(w_glNormal3d)    { glNormal3d(D(0), D(2), D(4)); RET(6); }

GL_FN(w_glTexCoord1f)  { glTexCoord1f(F(0)); RET(1); }
GL_FN(w_glTexCoord2f)  { glTexCoord2f(F(0), F(1)); RET(2); }
GL_FN(w_glTexCoord2fv) { glTexCoord2fv((const GLfloat*)P(0)); RET(1); }
GL_FN(w_glTexCoord2d)  { glTexCoord2d(D(0), D(2)); RET(4); }
GL_FN(w_glTexCoord3f)  { glTexCoord3f(F(0), F(1), F(2)); RET(3); }
GL_FN(w_glTexCoord4f)  { glTexCoord4f(F(0), F(1), F(2), F(3)); RET(4); }
GL_FN(w_glMultiTexCoord2fARB)  { glMultiTexCoord2fARB(A(0), F(1), F(2)); RET(3); }
GL_FN(w_glMultiTexCoord2fvARB) { glMultiTexCoord2fvARB(A(0), (const GLfloat*)P(1)); RET(2); }

/* Matrices (NOTE: glOrtho/glFrustum/glScaled/glTranslated/glRotated take 64-bit doubles!) */
GL_FN(w_glMatrixMode)   { glMatrixMode(A(0)); RET(1); }
GL_FN(w_glLoadIdentity) { glLoadIdentity(); RET(0); }
GL_FN(w_glPushMatrix)   { glPushMatrix(); RET(0); }
GL_FN(w_glPopMatrix)    { glPopMatrix(); RET(0); }
GL_FN(w_glLoadMatrixf)  { glLoadMatrixf((const GLfloat*)P(0)); RET(1); }
GL_FN(w_glMultMatrixf)  { glMultMatrixf((const GLfloat*)P(0)); RET(1); }
GL_FN(w_glLoadMatrixd)  { glLoadMatrixd((const GLdouble*)P(0)); RET(1); }
GL_FN(w_glMultMatrixd)  { glMultMatrixd((const GLdouble*)P(0)); RET(1); }
GL_FN(w_glTranslatef)   { glTranslatef(F(0), F(1), F(2)); RET(3); }
GL_FN(w_glTranslated)   { glTranslated(D(0), D(2), D(4)); RET(6); }
GL_FN(w_glRotatef)      { glRotatef(F(0), F(1), F(2), F(3)); RET(4); }
GL_FN(w_glRotated)      { glRotated(D(0), D(2), D(4), D(6)); RET(8); }
GL_FN(w_glScalef)       { glScalef(F(0), F(1), F(2)); RET(3); }
GL_FN(w_glScaled)       { glScaled(D(0), D(2), D(4)); RET(6); }
GL_FN(w_glOrtho)        { glOrtho(D(0), D(2), D(4), D(6), D(8), D(10)); RET(12); }
GL_FN(w_glFrustum)      { glFrustum(D(0), D(2), D(4), D(6), D(8), D(10)); RET(12); }
GL_FN(w_glViewport) {
    GLint x = I(0), y = I(1);
    GLsizei w = Z(2), h = Z(3);
    if (x == 0 && y == 0 && w >= 640 && h >= 480 && w <= 2048 && h <= 2048) {
        /* Guard against mid-frame sub-viewports (e.g. 1024x768 GUI/minimap passes inside
         * a 1366x768 or 1600x768 wide frame) overwriting p->screen_w or thrashing game_fbo!
         * Platform::windowSize (WWK_VA_WINDOW_W/H = 0x00A0F904/08) is the authoritative frame
         * dimension synced once per frame in wwk_hooks_pre_render(). */
        int32_t auth_w = (p && p->cpu.mem) ? (int32_t)mem_rd32(p->cpu.mem, WWK_VA_WINDOW_W) : 0;
        int32_t auth_h = (p && p->cpu.mem) ? (int32_t)mem_rd32(p->cpu.mem, WWK_VA_WINDOW_H) : 0;
        int target_w = (auth_w >= 640 && auth_w <= 2048) ? (int)auth_w : (int)w;
        int target_h = (auth_h >= 480 && auth_h <= 2048) ? (int)auth_h : (int)h;
        if ((int)w >= target_w && (int)h >= target_h) {
            p->screen_w = target_w;
            p->screen_h = target_h;
#ifndef WW_ANDROID_APP
            if (target_w != g_gl_w || target_h != g_gl_h) gl_resize_fbo(target_w, target_h);
#else
            int sc = atomic_load(&p->render_scale_pct);
            if (sc != 75) sc = 100;
            int fw = (target_w * sc) / 100;
            int fh = (target_h * sc) / 100;
            if (fw != g_gl_w || fh != g_gl_h) {
                g_gl_w = fw;
                g_gl_h = fh;
                wwk_android_gl_ensure_fbo(fw, fh);
            }
#endif
        }
    }
#ifdef WW_ANDROID_APP
    {
        int sc = atomic_load(&p->render_scale_pct);
        if (sc == 75) {
            x = (x * 75) / 100;
            y = (y * 75) / 100;
            w = (w * 75) / 100;
            h = (h * 75) / 100;
        }
    }
#endif
    glViewport(x, y, w, h);
    RET(4);
}
GL_FN(w_glScissor) {
    GLint x = I(0), y = I(1);
    GLsizei w = Z(2), h = Z(3);
#ifdef WW_ANDROID_APP
    if (atomic_load(&p->render_scale_pct) == 75) {
        x = (x * 75) / 100;
        y = (y * 75) / 100;
        w = (w * 75) / 100;
        h = (h * 75) / 100;
    }
#endif
    glScissor(x, y, w, h);
    RET(4);
}
GL_FN(w_glDepthRange)   { glDepthRange((GLclampd)D(0), (GLclampd)D(2)); RET(4); }
GL_FN(w_glClipPlane)    { glClipPlane(A(0), (const GLdouble*)P(1)); RET(2); }

/* State, Clearing, Blending, Depth, Stencil, Raster */
GL_FN(w_glEnable)       { glEnable(A(0)); RET(1); }
GL_FN(w_glDisable)      { glDisable(A(0)); RET(1); }
GL_FN(w_glIsEnabled)    { RETV(1, glIsEnabled(A(0))); }
GL_FN(w_glClear)        { glClear((GLbitfield)U(0)); RET(1); }
GL_FN(w_glClearColor) {
    GLfloat r = F(0), g = F(1), b = F(2), a = F(3);
    // In widescreen PlayGui, prevent bright white off-map void past terrain borders
    if (p->in_gameplay_gui && p->screen_w > 1024 && r > 0.78f && g > 0.78f && b > 0.78f) {
        r = 0.14f; g = 0.10f; b = 0.07f;
    }
    glClearColor(r, g, b, a);
    RET(4);
}
GL_FN(w_glClearDepth)   { glClearDepth((GLclampd)D(0)); RET(2); }
GL_FN(w_glClearStencil) { glClearStencil(I(0)); RET(1); }
GL_FN(w_glClearAccum)   { glClearAccum(F(0), F(1), F(2), F(3)); RET(4); }
GL_FN(w_glShadeModel)   { glShadeModel(A(0)); RET(1); }
GL_FN(w_glDepthFunc)    { glDepthFunc(A(0)); RET(1); }
GL_FN(w_glDepthMask)    { glDepthMask((GLboolean)U(0)); RET(1); }
GL_FN(w_glColorMask)    { glColorMask((GLboolean)U(0), (GLboolean)U(1), (GLboolean)U(2), (GLboolean)U(3)); RET(4); }
GL_FN(w_glCullFace)     { glCullFace(A(0)); RET(1); }
GL_FN(w_glFrontFace)    { glFrontFace(A(0)); RET(1); }
GL_FN(w_glBlendFunc)    { glBlendFunc(A(0), A(1)); RET(2); }
GL_FN(w_glBlendEquationEXT) { glBlendEquationEXT(A(0)); RET(1); }
GL_FN(w_glBlendColorEXT)    { glBlendColorEXT(F(0), F(1), F(2), F(3)); RET(4); }
GL_FN(w_glAlphaFunc)    { glAlphaFunc(A(0), F(1)); RET(2); }
GL_FN(w_glStencilFunc)  { glStencilFunc(A(0), I(1), U(2)); RET(3); }
GL_FN(w_glStencilOp)    { glStencilOp(A(0), A(1), A(2)); RET(3); }
GL_FN(w_glStencilMask)  { glStencilMask(U(0)); RET(1); }
GL_FN(w_glHint)         { glHint(A(0), A(1)); RET(2); }
GL_FN(w_glLineWidth)    { glLineWidth(F(0)); RET(1); }
GL_FN(w_glLineStipple)  { glLineStipple(I(0), (GLushort)U(1)); RET(2); }
GL_FN(w_glPointSize)    { glPointSize(F(0)); RET(1); }
GL_FN(w_glPolygonMode)  { glPolygonMode(A(0), A(1)); RET(2); }
GL_FN(w_glPolygonOffset){ glPolygonOffset(F(0), F(1)); RET(2); }
GL_FN(w_glPolygonStipple){ glPolygonStipple((const GLubyte*)P(0)); RET(1); }
GL_FN(w_glLogicOp)      { glLogicOp(A(0)); RET(1); }
GL_FN(w_glPushAttrib)   { glPushAttrib((GLbitfield)U(0)); RET(1); }
GL_FN(w_glPopAttrib)    { glPopAttrib(); RET(0); }
GL_FN(w_glPushClientAttrib) { glPushClientAttrib((GLbitfield)U(0)); RET(1); }
GL_FN(w_glPopClientAttrib)  { glPopClientAttrib(); RET(0); }
GL_FN(w_glFlush)        { glFlush(); RET(0); }
GL_FN(w_glFinish) {
#ifdef WW_ANDROID_APP
    glFlush();
#else
    glFinish();
#endif
    RET(0);
}
GL_FN(w_glDrawBuffer)   { (void)p; RET(1); /* Keep FBO color attachment 0 bound */ }
GL_FN(w_glReadBuffer)   { (void)p; RET(1); }
GL_FN(w_glRenderMode)   { RETV(1, glRenderMode(A(0))); }

/* Fog, Lighting, Materials */
GL_FN(w_glFogf)         { glFogf(A(0), F(1)); RET(2); }
GL_FN(w_glFogfv)        { glFogfv(A(0), (const GLfloat*)P(1)); RET(2); }
GL_FN(w_glFogi)         { glFogi(A(0), I(1)); RET(2); }
GL_FN(w_glFogiv)        { glFogiv(A(0), (const GLint*)P(1)); RET(2); }
GL_FN(w_glFogCoordfEXT) {
#ifndef WW_ANDROID_APP
    glFogCoordfEXT(F(0));
#endif
    RET(1);
}
GL_FN(w_glFogCoordPointerEXT) {
#ifndef WW_ANDROID_APP
    glFogCoordPointerEXT(A(0), Z(1), P(2));
#endif
    RET(3);
}
GL_FN(w_glLightf)       { glLightf(A(0), A(1), F(2)); RET(3); }
GL_FN(w_glLightfv)      { glLightfv(A(0), A(1), (const GLfloat*)P(2)); RET(3); }
GL_FN(w_glLighti)       { glLighti(A(0), A(1), I(2)); RET(3); }
GL_FN(w_glLightiv)      { glLightiv(A(0), A(1), (const GLint*)P(2)); RET(3); }
GL_FN(w_glLightModelf)  { glLightModelf(A(0), F(1)); RET(2); }
GL_FN(w_glLightModelfv) { glLightModelfv(A(0), (const GLfloat*)P(1)); RET(2); }
GL_FN(w_glLightModeli)  { glLightModeli(A(0), I(1)); RET(2); }
GL_FN(w_glLightModeliv) { glLightModeliv(A(0), (const GLint*)P(1)); RET(2); }
GL_FN(w_glMaterialf)    { glMaterialf(A(0), A(1), F(2)); RET(3); }
GL_FN(w_glMaterialfv)   { glMaterialfv(A(0), A(1), (const GLfloat*)P(2)); RET(3); }
GL_FN(w_glMateriali)    { glMateriali(A(0), A(1), I(2)); RET(3); }
GL_FN(w_glMaterialiv)   { glMaterialiv(A(0), A(1), (const GLint*)P(2)); RET(3); }
GL_FN(w_glColorMaterial){ glColorMaterial(A(0), A(1)); RET(2); }

/* Textures & Multitexturing */
GL_FN(w_glGenTextures)     { glGenTextures(Z(0), (GLuint*)P(1)); RET(2); }
GL_FN(w_glDeleteTextures)  { glDeleteTextures(Z(0), (const GLuint*)P(1)); RET(2); }
GL_FN(w_glBindTexture)     { glBindTexture(A(0), U(1)); RET(2); }
GL_FN(w_glIsTexture)       { RETV(1, glIsTexture(U(0))); }
GL_FN(w_glAreTexturesResident) { RETV(3, glAreTexturesResident(Z(0), (const GLuint*)P(1), (GLboolean*)P(2))); }
GL_FN(w_glPrioritizeTextures)  { glPrioritizeTextures(Z(0), (const GLuint*)P(1), (const GLclampf*)P(2)); RET(3); }
GL_FN(w_glActiveTextureARB)       { glActiveTextureARB(A(0)); RET(1); }
GL_FN(w_glClientActiveTextureARB) { glClientActiveTextureARB(A(0)); RET(1); }
GL_FN(w_glTexParameteri)   { glTexParameteri(A(0), A(1), I(2)); RET(3); }
GL_FN(w_glTexParameterf)   { glTexParameterf(A(0), A(1), F(2)); RET(3); }
GL_FN(w_glTexParameteriv)  { glTexParameteriv(A(0), A(1), (const GLint*)P(2)); RET(3); }
GL_FN(w_glTexParameterfv)  { glTexParameterfv(A(0), A(1), (const GLfloat*)P(2)); RET(3); }
GL_FN(w_glTexEnvi)         { glTexEnvi(A(0), A(1), I(2)); RET(3); }
GL_FN(w_glTexEnvf)         { glTexEnvf(A(0), A(1), F(2)); RET(3); }
GL_FN(w_glTexEnviv)        { glTexEnviv(A(0), A(1), (const GLint*)P(2)); RET(3); }
GL_FN(w_glTexEnvfv)        { glTexEnvfv(A(0), A(1), (const GLfloat*)P(2)); RET(3); }
GL_FN(w_glTexGeni)         { glTexGeni(A(0), A(1), I(2)); RET(3); }
GL_FN(w_glTexGenf)         { glTexGenf(A(0), A(1), F(2)); RET(3); }
GL_FN(w_glTexGend)         { glTexGend(A(0), A(1), D(2)); RET(4); }
GL_FN(w_glTexGeniv)        { glTexGeniv(A(0), A(1), (const GLint*)P(2)); RET(3); }
GL_FN(w_glTexGenfv)        { glTexGenfv(A(0), A(1), (const GLfloat*)P(2)); RET(3); }
GL_FN(w_glTexGendv)        { glTexGendv(A(0), A(1), (const GLdouble*)P(2)); RET(3); }
GL_FN(w_glTexImage1D) {
    glTexImage1D(A(0), I(1), I(2), Z(3), I(4), A(5), A(6), P(7));
    RET(8);
}
GL_FN(w_glTexImage2D) {
    glTexImage2D(A(0), I(1), I(2), Z(3), Z(4), I(5), A(6), A(7), P(8));
    RET(9);
}
GL_FN(w_glTexSubImage1D) {
    glTexSubImage1D(A(0), I(1), I(2), Z(3), A(4), A(5), P(6));
    RET(7);
}
GL_FN(w_glTexSubImage2D) {
    glTexSubImage2D(A(0), I(1), I(2), I(3), Z(4), Z(5), A(6), A(7), P(8));
    RET(9);
}
GL_FN(w_glCopyTexImage2D) {
    glCopyTexImage2D(A(0), I(1), A(2), I(3), I(4), Z(5), Z(6), I(7));
    RET(8);
}
GL_FN(w_glCopyTexSubImage2D) {
    glCopyTexSubImage2D(A(0), I(1), I(2), I(3), I(4), I(5), Z(6), Z(7));
    RET(8);
}
GL_FN(w_glCompressedTexImage2DARB) {
    glCompressedTexImage2DARB(A(0), I(1), A(2), Z(3), Z(4), I(5), Z(6), P(7));
    RET(8);
}
GL_FN(w_glCompressedTexSubImage2DARB) {
    glCompressedTexSubImage2DARB(A(0), I(1), I(2), I(3), Z(4), Z(5), A(6), Z(7), P(8));
    RET(9);
}
GL_FN(w_glPixelStorei)     { glPixelStorei(A(0), I(1)); RET(2); }
GL_FN(w_glPixelStoref)     { glPixelStoref(A(0), F(1)); RET(2); }
GL_FN(w_glPixelTransferi)  { glPixelTransferi(A(0), I(1)); RET(2); }
GL_FN(w_glPixelTransferf)  { glPixelTransferf(A(0), F(1)); RET(2); }
GL_FN(w_glPixelZoom)       { glPixelZoom(F(0), F(1)); RET(2); }
GL_FN(w_glReadPixels)      { glReadPixels(I(0), I(1), Z(2), Z(3), A(4), A(5), P(6)); RET(7); }
GL_FN(w_glDrawPixels)      { glDrawPixels(Z(0), Z(1), A(2), A(3), P(4)); RET(5); }
GL_FN(w_glCopyPixels)      { glCopyPixels(I(0), I(1), Z(2), Z(3), A(4)); RET(5); }
GL_FN(w_glBitmap)          { glBitmap(Z(0), Z(1), F(2), F(3), F(4), F(5), (const GLubyte*)P(6)); RET(7); }
GL_FN(w_glRasterPos2i)     { glRasterPos2i(I(0), I(1)); RET(2); }
GL_FN(w_glRasterPos2f)     { glRasterPos2f(F(0), F(1)); RET(2); }
GL_FN(w_glRecti)           { glRecti(I(0), I(1), I(2), I(3)); RET(4); }
GL_FN(w_glRectf)           { glRectf(F(0), F(1), F(2), F(3)); RET(4); }
GL_FN(w_glRectd)           { glRectd(D(0), D(2), D(4), D(6)); RET(8); }

/* Vertex Arrays */
GL_FN(w_glEnableClientState)  { glEnableClientState(A(0)); RET(1); }
GL_FN(w_glDisableClientState) { glDisableClientState(A(0)); RET(1); }
GL_FN(w_glVertexPointer)      { glVertexPointer(I(0), A(1), Z(2), P(3)); RET(4); }
GL_FN(w_glColorPointer)       { glColorPointer(I(0), A(1), Z(2), P(3)); RET(4); }
GL_FN(w_glTexCoordPointer)    { glTexCoordPointer(I(0), A(1), Z(2), P(3)); RET(4); }
GL_FN(w_glNormalPointer)      { glNormalPointer(A(0), Z(1), P(2)); RET(3); }
GL_FN(w_glInterleavedArrays)  { glInterleavedArrays(A(0), Z(1), P(2)); RET(3); }
GL_FN(w_glArrayElement)       { glArrayElement(I(0)); RET(1); }
GL_FN(w_glDrawArrays) {
    GLsizei cnt = Z(2);
    if (cnt > 0) glDrawArrays(A(0), I(1), cnt);
    RET(3);
}
GL_FN(w_glDrawElements) {
    GLsizei cnt = Z(1);
    const void* idx = P(3);
    if (cnt > 0 && idx) glDrawElements(A(0), cnt, A(2), idx);
    RET(4);
}
GL_FN(w_glLockArraysEXT)      { glLockArraysEXT(I(0), Z(1)); RET(2); }
GL_FN(w_glUnlockArraysEXT)    { glUnlockArraysEXT(); RET(0); }

/* Display Lists & Selection */
GL_FN(w_glGenLists)     { RETV(1, glGenLists(Z(0))); }
GL_FN(w_glNewList)      { glNewList(U(0), A(1)); RET(2); }
GL_FN(w_glEndList)      { glEndList(); RET(0); }
GL_FN(w_glCallList)     { glCallList(U(0)); RET(1); }
GL_FN(w_glCallLists)    { glCallLists(Z(0), A(1), P(2)); RET(3); }
GL_FN(w_glDeleteLists)  { glDeleteLists(U(0), Z(1)); RET(2); }
GL_FN(w_glListBase)     { glListBase(U(0)); RET(1); }
GL_FN(w_glIsList)       { RETV(1, glIsList(U(0))); }
GL_FN(w_glSelectBuffer) { glSelectBuffer(Z(0), (GLuint*)P(1)); RET(2); }
GL_FN(w_glFeedbackBuffer) { glFeedbackBuffer(Z(0), A(1), (GLfloat*)P(2)); RET(3); }
GL_FN(w_glInitNames)    { glInitNames(); RET(0); }
GL_FN(w_glLoadName)     { glLoadName(U(0)); RET(1); }
GL_FN(w_glPushName)     { glPushName(U(0)); RET(1); }
GL_FN(w_glPopName)      { glPopName(); RET(0); }

/* Queries */
GL_FN(w_glGetError) {
#ifdef WW_ANDROID_APP
    // Avoid synchronous Adreno/Mali GPU pipeline stalls during terrain streaming
    (void)p;
    RETV(0, 0u);
#else
    RETV(0, glGetError());
#endif
}
GL_FN(w_glGetIntegerv)  { glGetIntegerv(A(0), (GLint*)P(1)); RET(2); }
GL_FN(w_glGetFloatv)    { glGetFloatv(A(0), (GLfloat*)P(1)); RET(2); }
GL_FN(w_glGetDoublev)   { glGetDoublev(A(0), (GLdouble*)P(1)); RET(2); }
GL_FN(w_glGetBooleanv)  { glGetBooleanv(A(0), (GLboolean*)P(1)); RET(2); }
GL_FN(w_glGetTexImage)  { glGetTexImage(A(0), I(1), A(2), A(3), P(4)); RET(5); }
GL_FN(w_glGetTexLevelParameteriv) { glGetTexLevelParameteriv(A(0), I(1), A(2), (GLint*)P(3)); RET(4); }
GL_FN(w_glGetTexLevelParameterfv) { glGetTexLevelParameterfv(A(0), I(1), A(2), (GLfloat*)P(3)); RET(4); }
GL_FN(w_glGetTexParameteriv)      { glGetTexParameteriv(A(0), A(1), (GLint*)P(2)); RET(3); }
GL_FN(w_glGetTexParameterfv)      { glGetTexParameterfv(A(0), A(1), (GLfloat*)P(2)); RET(3); }
GL_FN(w_glGetTexEnviv)  { glGetTexEnviv(A(0), A(1), (GLint*)P(2)); RET(3); }
GL_FN(w_glGetTexEnvfv)  { glGetTexEnvfv(A(0), A(1), (GLfloat*)P(2)); RET(3); }
GL_FN(w_glGetLightfv)   { glGetLightfv(A(0), A(1), (GLfloat*)P(2)); RET(3); }
GL_FN(w_glGetMaterialfv){ glGetMaterialfv(A(0), A(1), (GLfloat*)P(2)); RET(3); }
GL_FN(w_glGetClipPlane) { glGetClipPlane(A(0), (GLdouble*)P(1)); RET(2); }

GL_FN(w_glGetString) {
    GLenum e = A(0);
    for (unsigned i = 0; i < g_string_count; i++) {
        if (g_string_enum[i] == e) { RETV(1, g_string_cache[i]); return; }
    }
    const char* s = NULL;
    if (e == GL_EXTENSIONS) {
        // Advertise the exact safe GL 1.x extension subset Torque benefits from
        // (avoiding broken NV VAR / S3TC / 3DFX vendor paths!)
        s = "GL_ARB_multitexture GL_ARB_texture_env_combine GL_EXT_texture_env_combine "
            "GL_ARB_texture_env_add GL_EXT_texture_env_add GL_EXT_compiled_vertex_array "
            "GL_EXT_blend_color GL_EXT_blend_minmax GL_EXT_blend_subtract "
            "GL_EXT_texture_edge_clamp GL_SGIS_texture_edge_clamp";
    } else {
        s = (const char*)glGetString(e);
        if (!s) s = "";
    }
    size_t len = strlen(s) + 1;
    uint32_t va = ww_heap_alloc(p, (uint32_t)len, true);
    if (!va) { RETV(1, 0u); return; }
    memcpy(C->mem + va, s, len);
    if (g_string_count < 16) {
        g_string_enum[g_string_count] = e;
        g_string_cache[g_string_count] = va;
        g_string_count++;
    }
    RETV(1, va);
}

/* Built-in Pure-C GLU Wrappers */
GL_FN(w_gluPerspective) { glu_make_perspective(D(0), D(2), D(4), D(6)); RET(8); }
GL_FN(w_gluLookAt)      { glu_make_lookat(D(0), D(2), D(4), D(6), D(8), D(10), D(12), D(14), D(16)); RET(18); }
GL_FN(w_gluOrtho2D)     { glOrtho(D(0), D(2), D(4), D(6), -1.0, 1.0); RET(8); }
GL_FN(w_gluBuild2DMipmaps) {
    int rc = glu_build_2d_mipmaps(A(0), I(1), Z(2), Z(3), A(4), A(5), P(6));
    RETV(7, rc);
}
GL_FN(w_gluBuild1DMipmaps) {
    glTexImage1D(A(0), 0, I(1), Z(2), 0, A(3), A(4), P(5));
    RETV(6, 0);
}
GL_FN(w_gluScaleImage) {
    int rc = glu_scale_image(A(0), Z(1), Z(2), A(3), P(4), Z(5), Z(6), A(7), P(8));
    RETV(9, rc);
}
GL_FN(w_gluProject) {
    double ox = D(0), oy = D(2), oz = D(4);
    const double* mm = (const double*)P(6);
    const double* pm = (const double*)P(7);
    const int32_t* vp = (const int32_t*)P(8);
    double* wx = (double*)P(9);
    double* wy = (double*)P(10);
    double* wz = (double*)P(11);
    if (!mm || !pm || !vp || !wx || !wy || !wz) { RETV(12, 0); return; }
    double eye[4], clip[4];
    for (int i = 0; i < 4; i++) eye[i] = mm[i]*ox + mm[4+i]*oy + mm[8+i]*oz + mm[12+i];
    for (int i = 0; i < 4; i++) clip[i] = pm[i]*eye[0] + pm[4+i]*eye[1] + pm[8+i]*eye[2] + pm[12+i]*eye[3];
    if (clip[3] == 0.0) { RETV(12, 0); return; }
    double nx = clip[0] / clip[3], ny = clip[1] / clip[3], nz = clip[2] / clip[3];
    *wx = vp[0] + (1.0 + nx) * vp[2] * 0.5;
    *wy = vp[1] + (1.0 + ny) * vp[3] * 0.5;
    *wz = (1.0 + nz) * 0.5;
    RETV(12, 1);
}
GL_FN(w_gluUnProject) {
    // 4x4 matrix inversion for exact gluUnProject
    double wx = D(0), wy = D(2), wz = D(4);
    const double* mm = (const double*)P(6);
    const double* pm = (const double*)P(7);
    const int32_t* vp = (const int32_t*)P(8);
    double* ox = (double*)P(9);
    double* oy = (double*)P(10);
    double* oz = (double*)P(11);
    if (!mm || !pm || !vp || !ox || !oy || !oz || vp[2] == 0 || vp[3] == 0) { RETV(12, 0); return; }
    double a[16], inv[16];
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++) {
            double s = 0.0;
            for (int k = 0; k < 4; k++) s += pm[k*4 + r] * mm[c*4 + k];
            a[c*4 + r] = s;
        }
    inv[0] = a[5]*a[10]*a[15] - a[5]*a[11]*a[14] - a[9]*a[6]*a[15] + a[9]*a[7]*a[14] + a[13]*a[6]*a[11] - a[13]*a[7]*a[10];
    inv[4] = -a[4]*a[10]*a[15] + a[4]*a[11]*a[14] + a[8]*a[6]*a[15] - a[8]*a[7]*a[14] - a[12]*a[6]*a[11] + a[12]*a[7]*a[10];
    inv[8] = a[4]*a[9]*a[15] - a[4]*a[11]*a[13] - a[8]*a[5]*a[15] + a[8]*a[7]*a[13] + a[12]*a[5]*a[11] - a[12]*a[7]*a[9];
    inv[12] = -a[4]*a[9]*a[14] + a[4]*a[10]*a[13] + a[8]*a[5]*a[14] - a[8]*a[6]*a[13] - a[12]*a[5]*a[10] + a[12]*a[6]*a[9];
    inv[1] = -a[1]*a[10]*a[15] + a[1]*a[11]*a[14] + a[9]*a[2]*a[15] - a[9]*a[3]*a[14] - a[13]*a[2]*a[11] + a[13]*a[3]*a[10];
    inv[5] = a[0]*a[10]*a[15] - a[0]*a[11]*a[14] - a[8]*a[2]*a[15] + a[8]*a[3]*a[14] + a[12]*a[2]*a[11] - a[12]*a[3]*a[10];
    inv[9] = -a[0]*a[9]*a[15] + a[0]*a[11]*a[13] + a[8]*a[1]*a[15] - a[8]*a[3]*a[13] - a[12]*a[1]*a[11] + a[12]*a[3]*a[9];
    inv[13] = a[0]*a[9]*a[14] - a[0]*a[10]*a[13] - a[8]*a[1]*a[14] + a[8]*a[2]*a[13] + a[12]*a[1]*a[10] - a[12]*a[2]*a[9];
    inv[2] = a[1]*a[6]*a[15] - a[1]*a[7]*a[14] - a[5]*a[2]*a[15] + a[5]*a[3]*a[14] + a[13]*a[2]*a[7] - a[13]*a[3]*a[6];
    inv[6] = -a[0]*a[6]*a[15] + a[0]*a[7]*a[14] + a[4]*a[2]*a[15] - a[4]*a[3]*a[14] - a[12]*a[2]*a[7] + a[12]*a[3]*a[6];
    inv[10] = a[0]*a[5]*a[15] - a[0]*a[7]*a[13] - a[4]*a[1]*a[15] + a[4]*a[3]*a[13] + a[12]*a[1]*a[7] - a[12]*a[3]*a[5];
    inv[14] = -a[0]*a[5]*a[14] + a[0]*a[6]*a[13] + a[4]*a[1]*a[14] - a[4]*a[2]*a[13] - a[12]*a[1]*a[6] + a[12]*a[2]*a[5];
    inv[3] = -a[1]*a[6]*a[11] + a[1]*a[7]*a[10] + a[5]*a[2]*a[11] - a[5]*a[3]*a[10] - a[9]*a[2]*a[7] + a[9]*a[3]*a[6];
    inv[7] = a[0]*a[6]*a[11] - a[0]*a[7]*a[10] - a[4]*a[2]*a[11] + a[4]*a[3]*a[10] + a[8]*a[2]*a[7] - a[8]*a[3]*a[6];
    inv[11] = -a[0]*a[5]*a[11] + a[0]*a[7]*a[9] + a[4]*a[1]*a[11] - a[4]*a[3]*a[9] - a[8]*a[1]*a[7] + a[8]*a[3]*a[5];
    inv[15] = a[0]*a[5]*a[10] - a[0]*a[6]*a[9] - a[4]*a[1]*a[10] + a[4]*a[2]*a[9] + a[8]*a[1]*a[6] - a[8]*a[2]*a[5];
    double det = a[0]*inv[0] + a[1]*inv[4] + a[2]*inv[8] + a[3]*inv[12];
    if (det == 0.0) { RETV(12, 0); return; }
    double inv_det = 1.0 / det;
    double in[4] = {
        (wx - vp[0]) * 2.0 / vp[2] - 1.0,
        (wy - vp[1]) * 2.0 / vp[3] - 1.0,
        2.0 * wz - 1.0,
        1.0
    };
    double out[4];
    for (int i = 0; i < 4; i++) {
        out[i] = (inv[i]*in[0] + inv[4+i]*in[1] + inv[8+i]*in[2] + inv[12+i]*in[3]) * inv_det;
    }
    if (out[3] == 0.0) { RETV(12, 0); return; }
    *ox = out[0] / out[3]; *oy = out[1] / out[3]; *oz = out[2] / out[3];
    RETV(12, 1);
}
GL_FN(w_gluPickMatrix) {
    double x = D(0), y = D(2), dx = D(4), dy = D(6);
    const int32_t* vp = (const int32_t*)P(8);
    if (vp && dx > 0.0 && dy > 0.0) {
        glTranslatef((GLfloat)((vp[2] - 2.0 * (x - vp[0])) / dx),
                     (GLfloat)((vp[3] - 2.0 * (y - vp[1])) / dy), 0.0f);
        glScalef((GLfloat)(vp[2] / dx), (GLfloat)(vp[3] / dy), 1.0f);
    }
    RET(9);
}

/* WGL & Presentation */
GL_FN(w_wglCreateContext)    { (void)gl_context_up(); RETV(1, 0x00030001u); }
GL_FN(w_wglMakeCurrent)      { (void)gl_context_up(); RETV(2, 1u); }
GL_FN(w_wglDeleteContext)    { RETV(1, 1u); }
GL_FN(w_wglGetProcAddress) {
    char nm[128];
    read_cstr(C, arg_u32(C, 0), nm, sizeof(nm));
    // Return 0 for NV/3DFX extensions we don't expose so Torque uses standard paths
    if (strstr(nm, "NV") || strstr(nm, "3DFX") || strstr(nm, "VertexBufferEXT")) {
        RETV(1, 0u);
        return;
    }
    RETV(1, ww_register_thunk(p, "opengl32.dll", nm));
}
GL_FN(w_wglSwapBuffers)      { wwk_gl_present(p); RETV(1, 1u); }
GL_FN(w_wglSetPixelFormat)   { RETV(3, 1u); }
GL_FN(w_wglChoosePixelFormat){ RETV(2, 1u); }
GL_FN(w_wglGetPixelFormat)   { RETV(1, 1u); }
GL_FN(w_wglDescribePixelFormat) {
    uint32_t nbytes = arg_u32(C, 2), pfd = arg_u32(C, 3);
    if (pfd && nbytes >= 40u) {
        memset(C->mem + pfd, 0, 40);
        mem_wr16(C->mem, pfd + 0u, 40u);
        mem_wr16(C->mem, pfd + 2u, 1u);
        mem_wr32(C->mem, pfd + 4u, 0x00000025u);
        mem_wr8(C->mem,  pfd + 9u, 32u);
        mem_wr8(C->mem,  pfd + 10u, 8u);
        mem_wr8(C->mem,  pfd + 12u, 8u);
        mem_wr8(C->mem,  pfd + 14u, 8u);
        mem_wr8(C->mem,  pfd + 16u, 8u);
        mem_wr8(C->mem,  pfd + 23u, 24u);
        mem_wr8(C->mem,  pfd + 24u, 8u);
    }
    RETV(4, 1u);
}
GL_FN(w_wglShareLists)        { RETV(2, 1u); }
GL_FN(w_wglUseFontBitmaps)    { RETV(4, 1u); }
GL_FN(w_wglUseFontOutlines)   { RETV(6, 1u); }
GL_FN(w_wglGetCurrentDC)      { RETV(0, 0x81000001u); }
GL_FN(w_wglGetCurrentContext) { RETV(0, g_ready ? 0x00030001u : 0u); }
GL_FN(w_wglSwapIntervalEXT)   { g_swap_interval = (int)I(0); RETV(1, 1u); }
GL_FN(w_wglGetSwapIntervalEXT){ RETV(0, g_swap_interval); }
GL_FN(w_wglGetExtensionsStringARB) {
    if (!g_ext_str_va) {
        const char* s = "WGL_EXT_swap_control";
        g_ext_str_va = ww_heap_alloc(p, (uint32_t)strlen(s) + 1u, true);
        if (g_ext_str_va) memcpy(C->mem + g_ext_str_va, s, strlen(s) + 1u);
    }
    RETV(1, g_ext_str_va);
}
GL_FN(w_dxLostSurface)        { RETV(0, 0u); }

/* ---- Sorted Handler Table (searched once at registration -> O(1) call) --- */

typedef struct {
    const char* name;
    WWThunkHandler fn;
} GlWrapEntry;

static const GlWrapEntry k_gl_wraps[] = {
    { "SwapBuffers", w_wglSwapBuffers },
    { "dxLostSurface", w_dxLostSurface },
    { "glActiveTextureARB", w_glActiveTextureARB },
    { "glAlphaFunc", w_glAlphaFunc },
    { "glAreTexturesResident", w_glAreTexturesResident },
    { "glArrayElement", w_glArrayElement },
    { "glBegin", w_glBegin },
    { "glBindTexture", w_glBindTexture },
    { "glBitmap", w_glBitmap },
    { "glBlendColorEXT", w_glBlendColorEXT },
    { "glBlendEquationEXT", w_glBlendEquationEXT },
    { "glBlendFunc", w_glBlendFunc },
    { "glCallList", w_glCallList },
    { "glCallLists", w_glCallLists },
    { "glClear", w_glClear },
    { "glClearAccum", w_glClearAccum },
    { "glClearColor", w_glClearColor },
    { "glClearDepth", w_glClearDepth },
    { "glClearStencil", w_glClearStencil },
    { "glClientActiveTextureARB", w_glClientActiveTextureARB },
    { "glClipPlane", w_glClipPlane },
    { "glColor3d", w_glColor3d },
    { "glColor3f", w_glColor3f },
    { "glColor3fv", w_glColor3fv },
    { "glColor3ub", w_glColor3ub },
    { "glColor3ubv", w_glColor3ubv },
    { "glColor4d", w_glColor4d },
    { "glColor4f", w_glColor4f },
    { "glColor4fv", w_glColor4fv },
    { "glColor4ub", w_glColor4ub },
    { "glColor4ubv", w_glColor4ubv },
    { "glColorMask", w_glColorMask },
    { "glColorMaterial", w_glColorMaterial },
    { "glColorPointer", w_glColorPointer },
    { "glCompressedTexImage2DARB", w_glCompressedTexImage2DARB },
    { "glCompressedTexSubImage2DARB", w_glCompressedTexSubImage2DARB },
    { "glCopyPixels", w_glCopyPixels },
    { "glCopyTexImage2D", w_glCopyTexImage2D },
    { "glCopyTexSubImage2D", w_glCopyTexSubImage2D },
    { "glCullFace", w_glCullFace },
    { "glDeleteLists", w_glDeleteLists },
    { "glDeleteTextures", w_glDeleteTextures },
    { "glDepthFunc", w_glDepthFunc },
    { "glDepthMask", w_glDepthMask },
    { "glDepthRange", w_glDepthRange },
    { "glDisable", w_glDisable },
    { "glDisableClientState", w_glDisableClientState },
    { "glDrawArrays", w_glDrawArrays },
    { "glDrawBuffer", w_glDrawBuffer },
    { "glDrawElements", w_glDrawElements },
    { "glDrawPixels", w_glDrawPixels },
    { "glEnable", w_glEnable },
    { "glEnableClientState", w_glEnableClientState },
    { "glEnd", w_glEnd },
    { "glEndList", w_glEndList },
    { "glFeedbackBuffer", w_glFeedbackBuffer },
    { "glFinish", w_glFinish },
    { "glFlush", w_glFlush },
    { "glFogCoordPointerEXT", w_glFogCoordPointerEXT },
    { "glFogCoordfEXT", w_glFogCoordfEXT },
    { "glFogf", w_glFogf },
    { "glFogfv", w_glFogfv },
    { "glFogi", w_glFogi },
    { "glFogiv", w_glFogiv },
    { "glFrontFace", w_glFrontFace },
    { "glFrustum", w_glFrustum },
    { "glGenLists", w_glGenLists },
    { "glGenTextures", w_glGenTextures },
    { "glGetBooleanv", w_glGetBooleanv },
    { "glGetClipPlane", w_glGetClipPlane },
    { "glGetDoublev", w_glGetDoublev },
    { "glGetError", w_glGetError },
    { "glGetFloatv", w_glGetFloatv },
    { "glGetIntegerv", w_glGetIntegerv },
    { "glGetLightfv", w_glGetLightfv },
    { "glGetMaterialfv", w_glGetMaterialfv },
    { "glGetString", w_glGetString },
    { "glGetTexEnvfv", w_glGetTexEnvfv },
    { "glGetTexEnviv", w_glGetTexEnviv },
    { "glGetTexImage", w_glGetTexImage },
    { "glGetTexLevelParameterfv", w_glGetTexLevelParameterfv },
    { "glGetTexLevelParameteriv", w_glGetTexLevelParameteriv },
    { "glGetTexParameterfv", w_glGetTexParameterfv },
    { "glGetTexParameteriv", w_glGetTexParameteriv },
    { "glHint", w_glHint },
    { "glInitNames", w_glInitNames },
    { "glInterleavedArrays", w_glInterleavedArrays },
    { "glIsEnabled", w_glIsEnabled },
    { "glIsList", w_glIsList },
    { "glIsTexture", w_glIsTexture },
    { "glLightModelf", w_glLightModelf },
    { "glLightModelfv", w_glLightModelfv },
    { "glLightModeli", w_glLightModeli },
    { "glLightModeliv", w_glLightModeliv },
    { "glLightf", w_glLightf },
    { "glLightfv", w_glLightfv },
    { "glLighti", w_glLighti },
    { "glLightiv", w_glLightiv },
    { "glLineStipple", w_glLineStipple },
    { "glLineWidth", w_glLineWidth },
    { "glListBase", w_glListBase },
    { "glLoadIdentity", w_glLoadIdentity },
    { "glLoadMatrixd", w_glLoadMatrixd },
    { "glLoadMatrixf", w_glLoadMatrixf },
    { "glLoadName", w_glLoadName },
    { "glLockArraysEXT", w_glLockArraysEXT },
    { "glLogicOp", w_glLogicOp },
    { "glMaterialf", w_glMaterialf },
    { "glMaterialfv", w_glMaterialfv },
    { "glMateriali", w_glMateriali },
    { "glMaterialiv", w_glMaterialiv },
    { "glMatrixMode", w_glMatrixMode },
    { "glMultMatrixd", w_glMultMatrixd },
    { "glMultMatrixf", w_glMultMatrixf },
    { "glMultiTexCoord2fARB", w_glMultiTexCoord2fARB },
    { "glMultiTexCoord2fvARB", w_glMultiTexCoord2fvARB },
    { "glNewList", w_glNewList },
    { "glNormal3d", w_glNormal3d },
    { "glNormal3f", w_glNormal3f },
    { "glNormal3fv", w_glNormal3fv },
    { "glNormalPointer", w_glNormalPointer },
    { "glOrtho", w_glOrtho },
    { "glPixelStoref", w_glPixelStoref },
    { "glPixelStorei", w_glPixelStorei },
    { "glPixelTransferf", w_glPixelTransferf },
    { "glPixelTransferi", w_glPixelTransferi },
    { "glPixelZoom", w_glPixelZoom },
    { "glPointSize", w_glPointSize },
    { "glPolygonMode", w_glPolygonMode },
    { "glPolygonOffset", w_glPolygonOffset },
    { "glPolygonStipple", w_glPolygonStipple },
    { "glPopAttrib", w_glPopAttrib },
    { "glPopClientAttrib", w_glPopClientAttrib },
    { "glPopMatrix", w_glPopMatrix },
    { "glPopName", w_glPopName },
    { "glPrioritizeTextures", w_glPrioritizeTextures },
    { "glPushAttrib", w_glPushAttrib },
    { "glPushClientAttrib", w_glPushClientAttrib },
    { "glPushMatrix", w_glPushMatrix },
    { "glPushName", w_glPushName },
    { "glRasterPos2f", w_glRasterPos2f },
    { "glRasterPos2i", w_glRasterPos2i },
    { "glReadBuffer", w_glReadBuffer },
    { "glReadPixels", w_glReadPixels },
    { "glRectd", w_glRectd },
    { "glRectf", w_glRectf },
    { "glRecti", w_glRecti },
    { "glRenderMode", w_glRenderMode },
    { "glRotated", w_glRotated },
    { "glRotatef", w_glRotatef },
    { "glScaled", w_glScaled },
    { "glScalef", w_glScalef },
    { "glScissor", w_glScissor },
    { "glSelectBuffer", w_glSelectBuffer },
    { "glShadeModel", w_glShadeModel },
    { "glStencilFunc", w_glStencilFunc },
    { "glStencilMask", w_glStencilMask },
    { "glStencilOp", w_glStencilOp },
    { "glTexCoord1f", w_glTexCoord1f },
    { "glTexCoord2d", w_glTexCoord2d },
    { "glTexCoord2f", w_glTexCoord2f },
    { "glTexCoord2fv", w_glTexCoord2fv },
    { "glTexCoord3f", w_glTexCoord3f },
    { "glTexCoord4f", w_glTexCoord4f },
    { "glTexCoordPointer", w_glTexCoordPointer },
    { "glTexEnvf", w_glTexEnvf },
    { "glTexEnvfv", w_glTexEnvfv },
    { "glTexEnvi", w_glTexEnvi },
    { "glTexEnviv", w_glTexEnviv },
    { "glTexGend", w_glTexGend },
    { "glTexGendv", w_glTexGendv },
    { "glTexGenf", w_glTexGenf },
    { "glTexGenfv", w_glTexGenfv },
    { "glTexGeni", w_glTexGeni },
    { "glTexGeniv", w_glTexGeniv },
    { "glTexImage1D", w_glTexImage1D },
    { "glTexImage2D", w_glTexImage2D },
    { "glTexParameterf", w_glTexParameterf },
    { "glTexParameterfv", w_glTexParameterfv },
    { "glTexParameteri", w_glTexParameteri },
    { "glTexParameteriv", w_glTexParameteriv },
    { "glTexSubImage1D", w_glTexSubImage1D },
    { "glTexSubImage2D", w_glTexSubImage2D },
    { "glTranslated", w_glTranslated },
    { "glTranslatef", w_glTranslatef },
    { "glUnlockArraysEXT", w_glUnlockArraysEXT },
    { "glVertex2d", w_glVertex2d },
    { "glVertex2f", w_glVertex2f },
    { "glVertex2fv", w_glVertex2fv },
    { "glVertex2i", w_glVertex2i },
    { "glVertex2iv", w_glVertex2iv },
    { "glVertex3d", w_glVertex3d },
    { "glVertex3f", w_glVertex3f },
    { "glVertex3fv", w_glVertex3fv },
    { "glVertex3i", w_glVertex3i },
    { "glVertex3iv", w_glVertex3iv },
    { "glVertex4f", w_glVertex4f },
    { "glVertex4fv", w_glVertex4fv },
    { "glVertexPointer", w_glVertexPointer },
    { "glViewport", w_glViewport },
    { "gluBuild1DMipmaps", w_gluBuild1DMipmaps },
    { "gluBuild2DMipmaps", w_gluBuild2DMipmaps },
    { "gluLookAt", w_gluLookAt },
    { "gluOrtho2D", w_gluOrtho2D },
    { "gluPerspective", w_gluPerspective },
    { "gluPickMatrix", w_gluPickMatrix },
    { "gluProject", w_gluProject },
    { "gluScaleImage", w_gluScaleImage },
    { "gluUnProject", w_gluUnProject },
    { "wglChoosePixelFormat", w_wglChoosePixelFormat },
    { "wglCreateContext", w_wglCreateContext },
    { "wglDeleteContext", w_wglDeleteContext },
    { "wglDescribePixelFormat", w_wglDescribePixelFormat },
    { "wglGetCurrentContext", w_wglGetCurrentContext },
    { "wglGetCurrentDC", w_wglGetCurrentDC },
    { "wglGetExtensionsStringARB", w_wglGetExtensionsStringARB },
    { "wglGetPixelFormat", w_wglGetPixelFormat },
    { "wglGetProcAddress", w_wglGetProcAddress },
    { "wglGetSwapIntervalEXT", w_wglGetSwapIntervalEXT },
    { "wglMakeCurrent", w_wglMakeCurrent },
    { "wglSetPixelFormat", w_wglSetPixelFormat },
    { "wglShareLists", w_wglShareLists },
    { "wglSwapBuffers", w_wglSwapBuffers },
    { "wglSwapIntervalEXT", w_wglSwapIntervalEXT },
    { "wglUseFontBitmapsA", w_wglUseFontBitmaps },
    { "wglUseFontOutlinesA", w_wglUseFontOutlines },
};

WWThunkHandler wwk_gl_resolve_handler(const char* sym, uint8_t* out_fallback_arity) {
    char clean[128];
    strip_gl_name(sym, clean, sizeof(clean));
    const unsigned n = (unsigned)(sizeof(k_gl_wraps) / sizeof(k_gl_wraps[0]));
    unsigned lo = 0, hi = n;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        int cmp = strcmp(clean, k_gl_wraps[mid].name);
        if (cmp == 0) return k_gl_wraps[mid].fn;
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    if (out_fallback_arity) {
        unsigned ar = gl_arity_lookup(clean);
        *out_fallback_arity = (ar <= 64u) ? (uint8_t)ar : 0xFFu;
    }
    return NULL;
}

bool wwk_gl_dynamic_call(WWProcess* p, const char* dll, const char* sym) {
    (void)dll;
    uint8_t fallback_arity = 0xFFu;
    WWThunkHandler fn = wwk_gl_resolve_handler(sym, &fallback_arity);
    if (fn) {
        fn(p);
        return true;
    }
    if (fallback_arity != 0xFFu) {
        static unsigned miss_logged = 0;
        if (miss_logged++ < 32 || p->trace_gl) {
            fprintf(stderr, "[GL] stubbed unimplemented %s (stdcall nargs=%u)\n", sym, fallback_arity);
        }
        ret_stdcall(&p->cpu, fallback_arity, 0u);
        return true;
    }
    return false;
}
