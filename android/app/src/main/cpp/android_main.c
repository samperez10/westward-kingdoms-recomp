/* Android ARM64 native entry & zero-readback gl4es -> GLES2 FBO compositor
 * for Westward Kingdoms.
 *
 * Architecture:
 *  - Game thread owns a real EGL + GLES2 context and initializes statically linked gl4es
 *    via initialize_gl4es() (built with NOX11=ON, NOEGL=ON, STATICLIB=ON, NO_INIT_CONSTRUCTOR=ON).
 *  - Torque renders GL 1.x directly through gl4es into an on-GPU FBO color texture (1024x768,
 *    auto-resized on glViewport).
 *  - On wglSwapBuffers -> wwk_android_gl_swap_buffers(), we flush gl4es, bind the real
 *    ANativeWindow default framebuffer (0) via dlsym'd libGLESv2.so pointers (zero symbol
 *    collision with gl4es!), blit the FBO texture with a single fullscreen quad (FIT 4:3 / FILL
 *    + WindowInsets IME panning), restore gl4es's FBO state, and call eglSwapBuffers().
 *  - Zero glReadPixels CPU readback!
 *  - When the Activity backgrounds (ANativeWindow destroyed), we switch EGL to a 1x1 pbuffer
 *    surface so the EGLContext and all Torque textures/display lists survive seamlessly!
 */
#define _GNU_SOURCE
#include "wwk_host.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef EGL_SYNC_FENCE_KHR
#define EGL_SYNC_FENCE_KHR 0x30F9
#endif
#ifndef EGL_FOREVER_KHR
#define EGL_FOREVER_KHR 0xFFFFFFFFFFFFFFFFULL
#endif
typedef void* WWKEGLSyncKHR;
typedef WWKEGLSyncKHR (*PFN_eglCreateSyncKHR)(EGLDisplay, EGLenum, const EGLint*);
typedef EGLBoolean    (*PFN_eglDestroySyncKHR)(EGLDisplay, WWKEGLSyncKHR);
typedef EGLint        (*PFN_eglWaitSyncKHR)(EGLDisplay, WWKEGLSyncKHR, EGLint);
typedef EGLint        (*PFN_eglClientWaitSyncKHR)(EGLDisplay, WWKEGLSyncKHR, EGLint, EGLTimeKHR);

#include <GL/gl.h>
#include <GL/glext.h>

/* gl4es manual init/shutdown (compiled with NO_INIT_CONSTRUCTOR=ON) */
extern void initialize_gl4es(void);
extern void close_gl4es(void);

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "WWKAndroid", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "WWKAndroid", __VA_ARGS__)

/* Expected VFS asset opens before first visible frame (calibrated on host) */
#define WWK_EXPECTED_BOOT_ASSETS 80

/* ---- Dynamic raw libGLESv2.so table (isolated from gl4es symbols) ---- */
typedef struct {
    void* lib;
    void     (*BindFramebuffer)(GLenum, GLuint);
    void     (*GenFramebuffers)(GLsizei, GLuint*);
    void     (*DeleteFramebuffers)(GLsizei, const GLuint*);
    void     (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    void     (*GenRenderbuffers)(GLsizei, GLuint*);
    void     (*DeleteRenderbuffers)(GLsizei, const GLuint*);
    void     (*BindRenderbuffer)(GLenum, GLuint);
    void     (*RenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);
    void     (*FramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
    GLenum   (*CheckFramebufferStatus)(GLenum);
    void     (*GenTextures)(GLsizei, GLuint*);
    void     (*DeleteTextures)(GLsizei, const GLuint*);
    void     (*BindTexture)(GLenum, GLuint);
    void     (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*);
    void     (*TexParameteri)(GLenum, GLenum, GLint);
    void     (*ActiveTexture)(GLenum);
    void     (*Viewport)(GLint, GLint, GLsizei, GLsizei);
    void     (*ClearColor)(GLclampf, GLclampf, GLclampf, GLclampf);
    void     (*Clear)(GLbitfield);
    void     (*Disable)(GLenum);
    void     (*Enable)(GLenum);
    GLboolean (*IsEnabled)(GLenum);
    void     (*GetIntegerv)(GLenum, GLint*);
    GLuint   (*CreateShader)(GLenum);
    void     (*ShaderSource)(GLuint, GLsizei, const GLchar* const*, const GLint*);
    void     (*CompileShader)(GLuint);
    void     (*GetShaderiv)(GLuint, GLenum, GLint*);
    void     (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei*, GLchar*);
    void     (*DeleteShader)(GLuint);
    GLuint   (*CreateProgram)(void);
    void     (*AttachShader)(GLuint, GLuint);
    void     (*LinkProgram)(GLuint);
    void     (*DeleteProgram)(GLuint);
    void     (*UseProgram)(GLuint);
    GLint    (*GetAttribLocation)(GLuint, const GLchar*);
    GLint    (*GetUniformLocation)(GLuint, const GLchar*);
    void     (*Uniform1i)(GLint, GLint);
    void     (*EnableVertexAttribArray)(GLuint);
    void     (*DisableVertexAttribArray)(GLuint);
    void     (*VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
    void     (*DrawArrays)(GLenum, GLint, GLsizei);
    void     (*BindBuffer)(GLenum, GLuint);
    void     (*ColorMask)(GLboolean, GLboolean, GLboolean, GLboolean);
    void     (*Flush)(void);
    void     (*Finish)(void);
} RawGLES2;

static RawGLES2 g_es;

static bool load_raw_gles2(void) {
    if (g_es.lib) return true;
    g_es.lib = dlopen("libGLESv2.so", RTLD_LAZY | RTLD_LOCAL);
    if (!g_es.lib) {
        LOGE("dlopen(libGLESv2.so) failed: %s", dlerror());
        return false;
    }
#define LOAD_ES(fn) g_es.fn = dlsym(g_es.lib, "gl" #fn)
    LOAD_ES(BindFramebuffer);
    LOAD_ES(GenFramebuffers);
    LOAD_ES(DeleteFramebuffers);
    LOAD_ES(FramebufferTexture2D);
    LOAD_ES(GenRenderbuffers);
    LOAD_ES(DeleteRenderbuffers);
    LOAD_ES(BindRenderbuffer);
    LOAD_ES(RenderbufferStorage);
    LOAD_ES(FramebufferRenderbuffer);
    LOAD_ES(CheckFramebufferStatus);
    LOAD_ES(GenTextures);
    LOAD_ES(DeleteTextures);
    LOAD_ES(BindTexture);
    LOAD_ES(TexImage2D);
    LOAD_ES(TexParameteri);
    LOAD_ES(ActiveTexture);
    LOAD_ES(Viewport);
    LOAD_ES(ClearColor);
    LOAD_ES(Clear);
    LOAD_ES(Disable);
    LOAD_ES(Enable);
    LOAD_ES(IsEnabled);
    LOAD_ES(GetIntegerv);
    LOAD_ES(CreateShader);
    LOAD_ES(ShaderSource);
    LOAD_ES(CompileShader);
    LOAD_ES(GetShaderiv);
    LOAD_ES(GetShaderInfoLog);
    LOAD_ES(DeleteShader);
    LOAD_ES(CreateProgram);
    LOAD_ES(AttachShader);
    LOAD_ES(LinkProgram);
    LOAD_ES(DeleteProgram);
    LOAD_ES(UseProgram);
    LOAD_ES(GetAttribLocation);
    LOAD_ES(GetUniformLocation);
    LOAD_ES(Uniform1i);
    LOAD_ES(EnableVertexAttribArray);
    LOAD_ES(DisableVertexAttribArray);
    LOAD_ES(VertexAttribPointer);
    LOAD_ES(DrawArrays);
    LOAD_ES(BindBuffer);
    LOAD_ES(ColorMask);
    LOAD_ES(Flush);
    LOAD_ES(Finish);
#undef LOAD_ES
    return g_es.BindFramebuffer != NULL && g_es.CreateProgram != NULL;
}

static const char* kVertSrc =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "  v_uv = a_uv;\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

static const char* kFragSrc =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "void main() {\n"
    "  gl_FragColor = vec4(texture2D(u_tex, v_uv).rgb, 1.0);\n"
    "}\n";

#ifndef GL_VERTEX_SHADER
#define GL_VERTEX_SHADER                0x8B31
#endif
#ifndef GL_FRAGMENT_SHADER
#define GL_FRAGMENT_SHADER              0x8B30
#endif
#ifndef GL_COMPILE_STATUS
#define GL_COMPILE_STATUS               0x8B81
#endif
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER                  0x8D40
#endif
#ifndef GL_RENDERBUFFER
#define GL_RENDERBUFFER                 0x8D41
#endif
#ifndef GL_COLOR_ATTACHMENT0
#define GL_COLOR_ATTACHMENT0            0x8CE0
#endif
#ifndef GL_DEPTH_ATTACHMENT
#define GL_DEPTH_ATTACHMENT             0x8D00
#endif
#ifndef GL_DEPTH_COMPONENT16
#define GL_DEPTH_COMPONENT16            0x81A5
#endif
#ifndef GL_DEPTH_COMPONENT24_OES
#define GL_DEPTH_COMPONENT24_OES        0x81A6
#endif
#ifndef GL_FRAMEBUFFER_COMPLETE
#define GL_FRAMEBUFFER_COMPLETE         0x8CD5
#endif
#ifndef GL_FRAMEBUFFER_BINDING
#define GL_FRAMEBUFFER_BINDING          0x8CA6
#endif
#ifndef GL_CURRENT_PROGRAM
#define GL_CURRENT_PROGRAM              0x8B8D
#endif
#ifndef GL_ARRAY_BUFFER
#define GL_ARRAY_BUFFER                 0x8892
#endif
#ifndef GL_ARRAY_BUFFER_BINDING
#define GL_ARRAY_BUFFER_BINDING         0x8894
#endif
#ifndef GL_ELEMENT_ARRAY_BUFFER
#define GL_ELEMENT_ARRAY_BUFFER         0x8893
#endif
#ifndef GL_ELEMENT_ARRAY_BUFFER_BINDING
#define GL_ELEMENT_ARRAY_BUFFER_BINDING 0x8895
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE                0x812F
#endif

typedef struct {
    JavaVM* jvm;
    pthread_mutex_t jni_mu;
    jobject activity_ref;
    jmethodID mid_msgbox;
    jmethodID mid_fatal_err;
    jmethodID mid_open_help;

    AAssetManager* asset_mgr;
    char save_dir[512];

    uint8_t* arena;
    WWProcess* proc;
    atomic_bool proc_alive;
    atomic_bool game_exited;
    atomic_bool in_messagebox;
    pthread_t game_tid;
    bool game_thread_valid;
    bool started;
    atomic_bool stop_requested;
    atomic_bool paused;
    atomic_bool aspect_fill;
    atomic_bool muted;
    atomic_bool hw_mouse_active;
    atomic_int ime_inset_px;
    atomic_int cam_pad_dx;
    atomic_int cam_pad_dy;
    atomic_int cam_speed_pct;
    atomic_int wide_game_w;
    atomic_int render_scale_pct;
    atomic_int load_stage;

    // EGL / GLES2 state owned strictly by game_thread_main:
    //  - ctx:      gl4es-exclusive context, permanently bound to pbuf_surf + game_fbo
    //  - blit_ctx: shared compositor context, exclusively owns blit_prog + win_surf
    EGLDisplay dpy;
    EGLConfig  cfg;
    EGLContext ctx;
    EGLContext blit_ctx;
    EGLSurface pbuf_surf;
    EGLSurface win_surf;
    ANativeWindow* cur_win;
    bool gl4es_ready;
    PFN_eglCreateSyncKHR     pfnCreateSyncKHR;
    PFN_eglDestroySyncKHR    pfnDestroySyncKHR;
    PFN_eglWaitSyncKHR       pfnWaitSyncKHR;
    PFN_eglClientWaitSyncKHR pfnClientWaitSyncKHR;
    uint64_t last_load_swap_us;
    bool was_loading_gui;
    int post_load_settle_frames;

    // Ping-pong double-buffered on-GPU offscreen FBOs that Torque renders into via gl4es
    // (eliminates cross-context texture read/write flicker on dialogs with zero CPU stall!)
    GLuint game_fbo[2];
    GLuint game_tex[2];
    GLuint game_depth;
    WWKEGLSyncKHR blit_done_sync[2];
    int fbo_idx;
    int fbo_w;
    int fbo_h;

    // Fullscreen quad blit program
    GLuint blit_prog;
    GLint  loc_pos;
    GLint  loc_uv;
    GLint  loc_tex;

    // NativeWindow handoff from UI thread -> game thread
    pthread_mutex_t win_mu;
    ANativeWindow* pending_win;
    bool win_changed;
    atomic_int view_w;
    atomic_int view_h;
    atomic_int vp_x, vp_y, vp_w, vp_h;
} WWKAndroidApp;

static WWKAndroidApp g_app;

/* ---- Async-Signal-Safe Android Native Crash Catcher (SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGABRT) ---- */
static uint8_t g_sig_alt_stack[65536];
static sigjmp_buf g_crash_jb;
static volatile sig_atomic_t g_crash_jb_valid = 0;
static volatile sig_atomic_t g_in_crash_handler = 0;
static char g_crash_log_path[600];
static char g_crash_report[1536];

static size_t crash_append_str(char* dst, size_t pos, size_t cap, const char* s) {
    if (!s) s = "?";
    while (*s && pos + 1 < cap) dst[pos++] = *s++;
    dst[pos] = '\0';
    return pos;
}

static size_t crash_append_hex(char* dst, size_t pos, size_t cap, uint64_t v, int digits) {
    static const char kHex[] = "0123456789abcdef";
    pos = crash_append_str(dst, pos, cap, "0x");
    for (int i = digits - 1; i >= 0 && pos + 1 < cap; i--) {
        dst[pos++] = kHex[(v >> (i * 4)) & 0xFu];
    }
    dst[pos] = '\0';
    return pos;
}

static size_t crash_append_u64(char* dst, size_t pos, size_t cap, uint64_t v) {
    char tmp[24];
    int n = 0;
    if (v == 0) tmp[n++] = '0';
    else { while (v > 0 && n < 22) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; } }
    while (n > 0 && pos + 1 < cap) dst[pos++] = tmp[--n];
    dst[pos] = '\0';
    return pos;
}

static const char* crash_sig_name(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGBUS:  return "SIGBUS";
        case SIGFPE:  return "SIGFPE";
        case SIGILL:  return "SIGILL";
        case SIGABRT: return "SIGABRT";
        default:      return "SIGNAL";
    }
}

static void android_crash_signal_handler(int sig, siginfo_t* si, void* uctx) {
    if (g_in_crash_handler) {
        signal(sig, SIG_DFL);
        raise(sig);
        return;
    }
    g_in_crash_handler = 1;

    size_t pos = 0;
    const size_t cap = sizeof(g_crash_report);
    g_crash_report[0] = '\0';

    pos = crash_append_str(g_crash_report, pos, cap, "Native ");
    pos = crash_append_str(g_crash_report, pos, cap, crash_sig_name(sig));
    pos = crash_append_str(g_crash_report, pos, cap, " (sig=");
    pos = crash_append_u64(g_crash_report, pos, cap, (uint64_t)(sig > 0 ? sig : 0));
    pos = crash_append_str(g_crash_report, pos, cap, " code=");
    pos = crash_append_u64(g_crash_report, pos, cap, (uint64_t)(si && si->si_code > 0 ? si->si_code : 0));
    pos = crash_append_str(g_crash_report, pos, cap, ")\n");

    uintptr_t addr = si ? (uintptr_t)si->si_addr : 0;
    uintptr_t base = (uintptr_t)g_app.arena;
    pos = crash_append_str(g_crash_report, pos, cap, "addr=");
    pos = crash_append_hex(g_crash_report, pos, cap, (uint64_t)addr, 16);
    if (base && addr >= base && addr < base + 0x100000000ULL) {
        pos = crash_append_str(g_crash_report, pos, cap, " guest_va=");
        pos = crash_append_hex(g_crash_report, pos, cap, (uint64_t)(addr - base), 8);
    }
    pos = crash_append_str(g_crash_report, pos, cap, "\n");

#if defined(__aarch64__)
    if (uctx) {
        ucontext_t* uc = (ucontext_t*)uctx;
        pos = crash_append_str(g_crash_report, pos, cap, "pc=");
        pos = crash_append_hex(g_crash_report, pos, cap, (uint64_t)uc->uc_mcontext.pc, 16);
        pos = crash_append_str(g_crash_report, pos, cap, " lr=");
        pos = crash_append_hex(g_crash_report, pos, cap, (uint64_t)uc->uc_mcontext.regs[30], 16);
        pos = crash_append_str(g_crash_report, pos, cap, "\n");
    }
#elif defined(__x86_64__)
    if (uctx) {
        ucontext_t* uc = (ucontext_t*)uctx;
        pos = crash_append_str(g_crash_report, pos, cap, "rip=");
        pos = crash_append_hex(g_crash_report, pos, cap, (uint64_t)uc->uc_mcontext.gregs[REG_RIP], 16);
        pos = crash_append_str(g_crash_report, pos, cap, "\n");
    }
#endif

    pos = crash_append_str(g_crash_report, pos, cap, "last_fn=");
    pos = crash_append_hex(g_crash_report, pos, cap, g_wwk_last_va, 8);
    pos = crash_append_str(g_crash_report, pos, cap, " last=");
    pos = crash_append_str(g_crash_report, pos, cap, g_wwk_last_dll ? g_wwk_last_dll : "?");
    pos = crash_append_str(g_crash_report, pos, cap, "!");
    pos = crash_append_str(g_crash_report, pos, cap, g_wwk_last_sym ? g_wwk_last_sym : "?");
    pos = crash_append_str(g_crash_report, pos, cap, "\n");

    WWProcess* p = g_app.proc;
    if (p) {
        pos = crash_append_str(g_crash_report, pos, cap, "frame=");
        pos = crash_append_u64(g_crash_report, pos, cap, p->frame_count);
        pos = crash_append_str(g_crash_report, pos, cap, " gui=");
        pos = crash_append_str(g_crash_report, pos, cap, p->root_gui_name[0] ? p->root_gui_name : "?");
        pos = crash_append_str(g_crash_report, pos, cap, "/");
        pos = crash_append_str(g_crash_report, pos, cap, p->top_gui_name[0] ? p->top_gui_name : "?");
        pos = crash_append_str(g_crash_report, pos, cap, " screen=");
        pos = crash_append_u64(g_crash_report, pos, cap, (uint64_t)(p->screen_w > 0 ? p->screen_w : 0));
        pos = crash_append_str(g_crash_report, pos, cap, "x");
        pos = crash_append_u64(g_crash_report, pos, cap, (uint64_t)(p->screen_h > 0 ? p->screen_h : 0));
        pos = crash_append_str(g_crash_report, pos, cap, "\n");

        CpuContext* c = &p->cpu;
        pos = crash_append_str(g_crash_report, pos, cap, "eax=");
        pos = crash_append_hex(g_crash_report, pos, cap, c->eax, 8);
        pos = crash_append_str(g_crash_report, pos, cap, " ecx=");
        pos = crash_append_hex(g_crash_report, pos, cap, c->ecx, 8);
        pos = crash_append_str(g_crash_report, pos, cap, " edx=");
        pos = crash_append_hex(g_crash_report, pos, cap, c->edx, 8);
        pos = crash_append_str(g_crash_report, pos, cap, " esp=");
        pos = crash_append_hex(g_crash_report, pos, cap, c->esp, 8);
        pos = crash_append_str(g_crash_report, pos, cap, "\n");

        if (c->mem && c->esp >= WW_STACK_BASE && c->esp + 16u < WW_STACK_TOP) {
            pos = crash_append_str(g_crash_report, pos, cap, "stk:");
            for (uint32_t i = 0; i < 4; i++) {
                pos = crash_append_str(g_crash_report, pos, cap, " ");
                pos = crash_append_hex(g_crash_report, pos, cap, mem_rd32(c->mem, c->esp + i * 4u), 8);
            }
            pos = crash_append_str(g_crash_report, pos, cap, "\nbt:");
            uint32_t bt_found = 0;
            for (uint32_t i = 0; i < 64u && bt_found < 8u && c->esp + (i + 1u) * 4u <= WW_STACK_TOP; i++) {
                uint32_t w = mem_rd32(c->mem, c->esp + i * 4u);
                if (w >= WWK_TEXT_LO && w < WWK_TEXT_HI) {
                    pos = crash_append_str(g_crash_report, pos, cap, " ");
                    pos = crash_append_hex(g_crash_report, pos, cap, w, 8);
                    bt_found++;
                }
            }
            pos = crash_append_str(g_crash_report, pos, cap, "\n");
        }
    }

    pos = crash_append_str(g_crash_report, pos, cap, "calls:");
    unsigned cend = g_wwk_call_pos;
    unsigned cstart = (cend > 8u) ? (cend - 8u) : 0u;
    for (unsigned i = cstart; i < cend; i++) {
        pos = crash_append_str(g_crash_report, pos, cap, " ");
        pos = crash_append_hex(g_crash_report, pos, cap, g_wwk_call_ring[i & (WW_CALL_RING_LEN - 1u)], 8);
    }
    pos = crash_append_str(g_crash_report, pos, cap, "\nrecent:");
    unsigned end = g_wwk_import_ring_pos;
    unsigned start = (end > 6u) ? (end - 6u) : 0u;
    for (unsigned i = start; i < end; i++) {
        const WWImportRingEntry* e = &g_wwk_import_ring[i & (WW_IMPORT_RING_LEN - 1u)];
        pos = crash_append_str(g_crash_report, pos, cap, " ");
        pos = crash_append_str(g_crash_report, pos, cap, e->sym ? e->sym : "?");
        pos = crash_append_str(g_crash_report, pos, cap, "@");
        pos = crash_append_hex(g_crash_report, pos, cap, e->caller, 8);
    }
    pos = crash_append_str(g_crash_report, pos, cap, "\n");

    // Persist immediately via async-signal-safe raw syscalls so next launch always shows it
    if (g_crash_log_path[0]) {
        int fd = open(g_crash_log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            (void)write(fd, g_crash_report, pos);
            close(fd);
        }
    }

    // If the fault occurred on game_thread_main, safely unwind to show the live copyable AlertDialog!
    if (g_crash_jb_valid && g_app.game_thread_valid && pthread_equal(pthread_self(), g_app.game_tid)) {
        g_crash_jb_valid = 0;
        siglongjmp(g_crash_jb, sig ? sig : 1);
    }

    // Other thread (e.g. audio): last_crash.txt is already on disk for next launch; re-raise default
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_android_crash_handlers(void) {
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = g_sig_alt_stack;
    ss.ss_size = sizeof(g_sig_alt_stack);
    ss.ss_flags = 0;
    (void)sigaltstack(&ss, NULL);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = android_crash_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS,  &sa, NULL);
    sigaction(SIGFPE,  &sa, NULL);
    sigaction(SIGILL,  &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

static JNIEnv* attach_jni(bool* did_attach) {
    *did_attach = false;
    if (!g_app.jvm) return NULL;
    JNIEnv* env = NULL;
    jint r = (*g_app.jvm)->GetEnv(g_app.jvm, (void**)&env, JNI_VERSION_1_6);
    if (r == JNI_OK) return env;
    if ((*g_app.jvm)->AttachCurrentThread(g_app.jvm, &env, NULL) == JNI_OK) {
        *did_attach = true;
        return env;
    }
    return NULL;
}

static void detach_jni(bool did_attach) {
    if (did_attach && g_app.jvm) (*g_app.jvm)->DetachCurrentThread(g_app.jvm);
}

static jobject acquire_activity_local(JNIEnv* env) {
    jobject local = NULL;
    pthread_mutex_lock(&g_app.jni_mu);
    if (g_app.activity_ref) local = (*env)->NewLocalRef(env, g_app.activity_ref);
    pthread_mutex_unlock(&g_app.jni_mu);
    return local;
}

// ---- JNI Callbacks from WWProcess ----

static int on_android_messagebox(void* user, const char* caption, const char* text, uint32_t flags) {
    (void)user;
    if (!g_app.mid_msgbox) return 1;
    bool did_attach = false;
    JNIEnv* env = attach_jni(&did_attach);
    if (!env) return 1;
    jobject act = acquire_activity_local(env);
    if (!act) { detach_jni(did_attach); return 1; }

    atomic_store(&g_app.in_messagebox, true);
    jstring jcap = (*env)->NewStringUTF(env, caption ? caption : "Westward Kingdoms");
    jstring jtxt = (*env)->NewStringUTF(env, text ? text : "");
    jint rc = (*env)->CallIntMethod(env, act, g_app.mid_msgbox, jcap, jtxt, (jint)flags);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); rc = 1; }
    (*env)->DeleteLocalRef(env, jcap);
    (*env)->DeleteLocalRef(env, jtxt);
    (*env)->DeleteLocalRef(env, act);
    atomic_store(&g_app.in_messagebox, false);
    detach_jni(did_attach);
    return (int)rc;
}

static void on_android_error(void* user, const char* msg) {
    (void)user;
    LOGE("FATAL TRAP: %s", msg ? msg : "unknown");
    if (!g_app.mid_fatal_err) return;
    bool did_attach = false;
    JNIEnv* env = attach_jni(&did_attach);
    if (!env) return;
    jobject act = acquire_activity_local(env);
    if (!act) { detach_jni(did_attach); return; }

    atomic_store(&g_app.in_messagebox, true);
    jstring jmsg = (*env)->NewStringUTF(env, msg ? msg : "Unknown runtime trap");
    (*env)->CallVoidMethod(env, act, g_app.mid_fatal_err, jmsg);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, jmsg);
    (*env)->DeleteLocalRef(env, act);
    detach_jni(did_attach);
}

static void on_android_open_help(void* user, const char* target) {
    (void)user; (void)target;
    if (!g_app.mid_open_help) return;
    bool did_attach = false;
    JNIEnv* env = attach_jni(&did_attach);
    if (!env) return;
    jobject act = acquire_activity_local(env);
    if (!act) { detach_jni(did_attach); return; }
    (*env)->CallVoidMethod(env, act, g_app.mid_open_help);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, act);
    detach_jni(did_attach);
}

// ---- EGL / gl4es / On-GPU FBO Compositor ----

static GLuint compile_es_shader(GLenum type, const char* src) {
    GLuint s = g_es.CreateShader(type);
    g_es.ShaderSource(s, 1, &src, NULL);
    g_es.CompileShader(s);
    GLint ok = 0;
    g_es.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        g_es.GetShaderInfoLog(s, sizeof(log), NULL, log);
        LOGE("GLES2 shader error: %s", log);
    }
    return s;
}

static void create_or_resize_game_fbo(int w, int h) {
    if (w < 64 || h < 64) return;
    if (g_app.game_fbo[0] && g_app.fbo_w == w && g_app.fbo_h == h) return;

    if (!g_app.game_fbo[0]) {
        g_es.GenFramebuffers(2, g_app.game_fbo);
        g_es.GenTextures(2, g_app.game_tex);
        g_es.GenRenderbuffers(1, &g_app.game_depth);
    }

    g_es.BindRenderbuffer(GL_RENDERBUFFER, g_app.game_depth);
    g_es.RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24_OES, w, h);

    for (int i = 0; i < 2; i++) {
        g_es.BindTexture(GL_TEXTURE_2D, g_app.game_tex[i]);
        g_es.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        g_es.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        g_es.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        g_es.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        g_es.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

        g_es.BindFramebuffer(GL_FRAMEBUFFER, g_app.game_fbo[i]);
        g_es.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_app.game_tex[i], 0);
        g_es.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_app.game_depth);
        if (i == 0 && g_es.CheckFramebufferStatus &&
            g_es.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            g_es.BindRenderbuffer(GL_RENDERBUFFER, g_app.game_depth);
            g_es.RenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, w, h);
            g_es.FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, g_app.game_depth);
            LOGI("FBO depth fallback to DEPTH_COMPONENT16 (status=0x%x)",
                 g_es.CheckFramebufferStatus(GL_FRAMEBUFFER));
        }
    }
    g_app.fbo_idx = 0;
    g_es.BindFramebuffer(GL_FRAMEBUFFER, g_app.game_fbo[0]);
    g_app.fbo_w = w;
    g_app.fbo_h = h;
    LOGI("Double-buffered GPU FBO ready: %dx%d (fbo=[%u,%u] tex=[%u,%u])",
         w, h, g_app.game_fbo[0], g_app.game_fbo[1], g_app.game_tex[0], g_app.game_tex[1]);
}

static void init_blit_program(void) {
    if (g_app.blit_prog) return;
    GLuint vs = compile_es_shader(GL_VERTEX_SHADER, kVertSrc);
    GLuint fs = compile_es_shader(GL_FRAGMENT_SHADER, kFragSrc);
    g_app.blit_prog = g_es.CreateProgram();
    g_es.AttachShader(g_app.blit_prog, vs);
    g_es.AttachShader(g_app.blit_prog, fs);
    g_es.LinkProgram(g_app.blit_prog);
    g_es.DeleteShader(vs);
    g_es.DeleteShader(fs);
    g_app.loc_pos = g_es.GetAttribLocation(g_app.blit_prog, "a_pos");
    g_app.loc_uv  = g_es.GetAttribLocation(g_app.blit_prog, "a_uv");
    g_app.loc_tex = g_es.GetUniformLocation(g_app.blit_prog, "u_tex");
}

static uint64_t android_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

static void android_sync_window_surface(void) {
    pthread_mutex_lock(&g_app.win_mu);
    bool changed = g_app.win_changed;
    ANativeWindow* next = g_app.pending_win;
    if (changed) {
        g_app.win_changed = false;
        if (next) ANativeWindow_acquire(next);
    }
    pthread_mutex_unlock(&g_app.win_mu);

    if (!changed) return;

    // g_app.ctx stays bound to pbuf_surf so destroying/creating win_surf NEVER disturbs gl4es!
    if (g_app.win_surf != EGL_NO_SURFACE && g_app.dpy != EGL_NO_DISPLAY) {
        eglDestroySurface(g_app.dpy, g_app.win_surf);
        g_app.win_surf = EGL_NO_SURFACE;
    }
    if (g_app.cur_win) {
        ANativeWindow_release(g_app.cur_win);
        g_app.cur_win = NULL;
    }
    g_app.cur_win = next;
    if (g_app.cur_win && g_app.dpy != EGL_NO_DISPLAY && g_app.blit_ctx != EGL_NO_CONTEXT) {
        g_app.win_surf = eglCreateWindowSurface(g_app.dpy, g_app.cfg, g_app.cur_win, NULL);
        if (g_app.win_surf != EGL_NO_SURFACE) {
            eglMakeCurrent(g_app.dpy, g_app.win_surf, g_app.win_surf, g_app.blit_ctx);
            eglSwapInterval(g_app.dpy, 1);
            eglMakeCurrent(g_app.dpy, g_app.pbuf_surf, g_app.pbuf_surf, g_app.ctx);
            if (g_app.game_fbo[g_app.fbo_idx]) {
                g_es.BindFramebuffer(GL_FRAMEBUFFER, g_app.game_fbo[g_app.fbo_idx]);
            }
            LOGI("Bound new ANativeWindow EGLSurface on shared blit_ctx (gl4es untouched!)");
        } else {
            LOGE("eglCreateWindowSurface failed: 0x%x", eglGetError());
        }
    }
}

void wwk_android_gl_ensure_context(void) {
    if (g_app.ctx != EGL_NO_CONTEXT) return;
    if (!load_raw_gles2()) return;

    g_app.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_app.dpy == EGL_NO_DISPLAY || !eglInitialize(g_app.dpy, NULL, NULL)) {
        LOGE("eglInitialize failed");
        return;
    }
    const EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_DEPTH_SIZE, 16,
        EGL_NONE
    };
    EGLint n = 0;
    eglChooseConfig(g_app.dpy, cfg_attr, &g_app.cfg, 1, &n);
    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    g_app.ctx = eglCreateContext(g_app.dpy, g_app.cfg, EGL_NO_CONTEXT, ctx_attr);
    // Dedicated shared compositor context: isolates blit_prog/vertex-attribs from gl4es!
    g_app.blit_ctx = eglCreateContext(g_app.dpy, g_app.cfg, g_app.ctx, ctx_attr);

    g_app.pfnCreateSyncKHR     = (PFN_eglCreateSyncKHR)eglGetProcAddress("eglCreateSyncKHR");
    g_app.pfnDestroySyncKHR    = (PFN_eglDestroySyncKHR)eglGetProcAddress("eglDestroySyncKHR");
    g_app.pfnWaitSyncKHR       = (PFN_eglWaitSyncKHR)eglGetProcAddress("eglWaitSyncKHR");
    g_app.pfnClientWaitSyncKHR = (PFN_eglClientWaitSyncKHR)eglGetProcAddress("eglClientWaitSyncKHR");

    const EGLint pbuf_attr[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
    g_app.pbuf_surf = eglCreatePbufferSurface(g_app.dpy, g_app.cfg, pbuf_attr);

    // Compile blit shader strictly inside blit_ctx
    if (g_app.blit_ctx != EGL_NO_CONTEXT) {
        eglMakeCurrent(g_app.dpy, g_app.pbuf_surf, g_app.pbuf_surf, g_app.blit_ctx);
        init_blit_program();
    }

    // Activate gl4es context permanently on pbuf_surf
    eglMakeCurrent(g_app.dpy, g_app.pbuf_surf, g_app.pbuf_surf, g_app.ctx);

    if (!g_app.gl4es_ready) {
        setenv("LIBGL_ES", "2", 0);
        setenv("LIBGL_FB", "0", 0);
        setenv("LIBGL_GL", "15", 0);
        setenv("LIBGL_MIPMAP", "1", 0);
        setenv("LIBGL_NPOT", "2", 0);
        // Disable deferred draw batching (LIBGL_BATCH=0) so Torque's transient combat/particle
        // client vertex arrays are consumed synchronously before reuse (zero gl4es heap faults!)
        setenv("LIBGL_BATCH", "0", 0);
        setenv("LIBGL_NOERROR", "1", 0);
        setenv("LIBGL_FASTMATH", "1", 0);
        // Disable dynamic VBO reallocation (prevents 20-50ms Adreno 630 tiling stalls
        // when panning reveals dynamic Torque terrain & particle vertex arrays!)
        setenv("LIBGL_USEVBO", "0", 0);
        setenv("LIBGL_VAO", "0", 0);
        setenv("LIBGL_TEXSTREAM", "0", 0);
        setenv("LIBGL_SILENTSTUB", "1", 0);
        initialize_gl4es();
        g_app.gl4es_ready = true;
        LOGI("gl4es initialized on hardware GLES2 context (shared blit_ctx=%p fence=%d)!",
             (void*)g_app.blit_ctx, g_app.pfnCreateSyncKHR != NULL);
    }

    create_or_resize_game_fbo(1024, 768);
    android_sync_window_surface();
}

void wwk_android_gl_bind_game_fbo(void) {
    if (g_app.game_fbo[g_app.fbo_idx] && g_es.BindFramebuffer) {
        g_es.BindFramebuffer(GL_FRAMEBUFFER, g_app.game_fbo[g_app.fbo_idx]);
    }
}

void wwk_android_gl_ensure_fbo(int w, int h) {
    if (g_app.dpy == EGL_NO_DISPLAY || g_app.ctx == EGL_NO_CONTEXT) return;
    if (w < 64 || h < 64 || w > 2048 || h > 2048) return;
    if (g_app.fbo_w != w || g_app.fbo_h != h) {
        create_or_resize_game_fbo(w, h);
    }
}

static void compute_viewport(int vw, int vh, int gw, int gh, bool fill, int ime_px,
                             int* ox, int* oy, int* ow, int* oh) {
    if (vw <= 0 || vh <= 0) { *ox = 0; *oy = 0; *ow = 1; *oh = 1; return; }
    int x = 0, y = 0, w = vw, h = vh;
    if (!fill) {
        const float target = (gw > 0 && gh > 0) ? ((float)gw / (float)gh) : (4.0f / 3.0f);
        const float cur = (float)vw / (float)vh;
        if (cur > target) {
            w = (int)(vh * target + 0.5f);
            x = (vw - w) / 2;
        } else {
            h = (int)(vw / target + 0.5f);
            y = (vh - h) / 2;
        }
    }
    if (ime_px > 0 && g_app.proc && g_app.proc->ime_visible && gh > 0) {
        int box_bottom_game = g_app.proc->ime_y + g_app.proc->ime_h + 24;
        if (box_bottom_game > gh) box_bottom_game = gh;
        int box_bottom_view = y + (box_bottom_game * h) / gh;
        int visible_bottom = vh - ime_px - 12;
        if (box_bottom_view > visible_bottom) {
            int shift = box_bottom_view - visible_bottom;
            int max_shift = (h * 45) / 100;
            if (shift > max_shift) shift = max_shift;
            y -= shift;
        }
    }
    *ox = x; *oy = y; *ow = w; *oh = h;
}

void wwk_android_gl_swap_buffers(WWProcess* p) {
    // Pause cleanly when Activity is in background
    while (atomic_load(&g_app.paused) && !atomic_load(&g_app.stop_requested) && !atomic_load(&p->quit_requested)) {
        android_sync_window_surface();
        usleep(16000);
    }

    android_sync_window_surface();

    int gw = (p && p->screen_w > 0) ? p->screen_w : 1024;
    int gh = (p && p->screen_h > 0) ? p->screen_h : 768;
    int sc = p ? atomic_load(&p->render_scale_pct) : 100;
    if (sc != 75) sc = 100;
    int fw = (gw * sc) / 100;
    int fh = (gh * sc) / 100;

    // Fast-load VSync pacing + zero-flicker LoadingGui -> PlayGui transition settle:
    //  1. During LoadingGui/GameLoadingGui, present smoothly at 30 Hz so boot/level loads
    //     finish in ~2-4s instead of ~43s.
    //  2. The instant LoadingGui finishes and Torque transitions into PlayGui, hold the
    //     clean loading frame on the display for 2 transient init frames while PlayGui
    //     settles its 3D scene, PlayHUD bounds, and Hor+ widescreen FBO — completely
    //     eliminating the 1-frame flash / 4:3->Wide pop right after loading!
    bool is_loading = (p && (strcmp(p->root_gui_name, "LoadingGui") == 0 ||
                             strcmp(p->root_gui_name, "GameLoadingGui") == 0));
    if (is_loading) {
        g_app.was_loading_gui = true;
        g_app.post_load_settle_frames = 2;
        if (p->first_nonblack_presented) {
            uint64_t now_us = android_mono_us();
            if (now_us - g_app.last_load_swap_us < 33333ull) {
                return;
            }
            g_app.last_load_swap_us = now_us;
        }
    } else if (g_app.was_loading_gui) {
        if (g_app.post_load_settle_frames > 0) {
            g_app.post_load_settle_frames--;
            if (g_app.fbo_w != fw || g_app.fbo_h != fh) {
                create_or_resize_game_fbo(fw, fh);
            }
            return;
        }
        g_app.was_loading_gui = false;
    }

    // Never reallocate game_fbo RIGHT BEFORE blitting game_tex[cur] (that would wipe the
    // just-rendered frame and flash 1 blank/black frame!). Only initialize if unallocated;
    // any resize is applied cleanly AFTER eglSwapBuffers for the NEXT frame.
    if (g_app.game_fbo[0] == 0 || g_app.game_fbo[1] == 0) {
        create_or_resize_game_fbo(fw, fh);
    }

    // Flush gl4es batched GL 1.x draw commands into g_app.game_fbo
    glFlush();

    if (g_app.win_surf == EGL_NO_SURFACE || g_app.blit_ctx == EGL_NO_CONTEXT || !g_app.blit_prog) {
        return;
    }

    const int cur = g_app.fbo_idx;
    const bool has_fence = (g_app.pfnCreateSyncKHR != NULL && g_app.pfnDestroySyncKHR != NULL &&
                            (g_app.pfnWaitSyncKHR != NULL || g_app.pfnClientWaitSyncKHR != NULL));

    // Synchronize game_tex[cur] writes before cross-context sampling (GPU-side fence: zero CPU stall!)
    WWKEGLSyncKHR render_sync = NULL;
    if (has_fence) {
        render_sync = g_app.pfnCreateSyncKHR(g_app.dpy, EGL_SYNC_FENCE_KHR, NULL);
        if (g_es.Flush) g_es.Flush();
    } else if (g_es.Finish) {
        g_es.Finish();
    }

    // Switch exclusively to shared blit_ctx (gl4es's GLES2 state cache is 100% untouched!)
    if (!eglMakeCurrent(g_app.dpy, g_app.win_surf, g_app.win_surf, g_app.blit_ctx)) {
        if (render_sync) g_app.pfnDestroySyncKHR(g_app.dpy, render_sync);
        eglMakeCurrent(g_app.dpy, g_app.pbuf_surf, g_app.pbuf_surf, g_app.ctx);
        if (g_app.game_fbo[cur]) g_es.BindFramebuffer(GL_FRAMEBUFFER, g_app.game_fbo[cur]);
        return;
    }

    if (render_sync) {
        if (g_app.pfnWaitSyncKHR) {
            g_app.pfnWaitSyncKHR(g_app.dpy, render_sync, 0);
        } else if (g_app.pfnClientWaitSyncKHR) {
            g_app.pfnClientWaitSyncKHR(g_app.dpy, render_sync, 0, EGL_FOREVER_KHR);
        }
    }

    EGLint vw = 0, vh = 0;
    eglQuerySurface(g_app.dpy, g_app.win_surf, EGL_WIDTH, &vw);
    eglQuerySurface(g_app.dpy, g_app.win_surf, EGL_HEIGHT, &vh);
    atomic_store(&g_app.view_w, (int)vw);
    atomic_store(&g_app.view_h, (int)vh);

    int vx, vy, vpw, vph;
    compute_viewport(vw, vh, gw, gh, atomic_load(&g_app.aspect_fill),
                     atomic_load(&g_app.ime_inset_px), &vx, &vy, &vpw, &vph);
    atomic_store(&g_app.vp_x, vx);
    atomic_store(&g_app.vp_y, vy);
    atomic_store(&g_app.vp_w, vpw);
    atomic_store(&g_app.vp_h, vph);

    // Composite shared g_app.game_tex[cur] onto ANativeWindow framebuffer 0 (ZERO glReadPixels!)
    static const GLfloat kQuad[16] = {
        -1.0f, -1.0f, 0.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 0.0f,
        -1.0f,  1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 1.0f,
    };
    g_es.BindFramebuffer(GL_FRAMEBUFFER, 0);
    g_es.Disable(GL_SCISSOR_TEST);
    g_es.Disable(GL_DEPTH_TEST);
    g_es.Disable(GL_BLEND);
    g_es.Disable(GL_CULL_FACE);
    g_es.ColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    g_es.Viewport(0, 0, vw, vh);
    g_es.ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    g_es.Clear(GL_COLOR_BUFFER_BIT);

    int gl_y = vh - (vy + vph);
    g_es.Viewport(vx, gl_y, vpw, vph);
    g_es.UseProgram(g_app.blit_prog);
    g_es.ActiveTexture(GL_TEXTURE0);
    g_es.BindTexture(GL_TEXTURE_2D, g_app.game_tex[cur]);
    g_es.Uniform1i(g_app.loc_tex, 0);
    g_es.EnableVertexAttribArray((GLuint)g_app.loc_pos);
    g_es.EnableVertexAttribArray((GLuint)g_app.loc_uv);
    g_es.VertexAttribPointer((GLuint)g_app.loc_pos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), kQuad);
    g_es.VertexAttribPointer((GLuint)g_app.loc_uv,  2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), kQuad + 2);
    g_es.DrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    if (!eglSwapBuffers(g_app.dpy, g_app.win_surf)) {
        EGLint err = eglGetError();
        LOGE("eglSwapBuffers failed (err=0x%x)", err);
        if (err == EGL_BAD_SURFACE || err == EGL_BAD_NATIVE_WINDOW) {
            if (render_sync) g_app.pfnDestroySyncKHR(g_app.dpy, render_sync);
            eglMakeCurrent(g_app.dpy, g_app.pbuf_surf, g_app.pbuf_surf, g_app.ctx);
            eglDestroySurface(g_app.dpy, g_app.win_surf);
            g_app.win_surf = EGL_NO_SURFACE;
            if (g_app.game_fbo[cur]) g_es.BindFramebuffer(GL_FRAMEBUFFER, g_app.game_fbo[cur]);
            return;
        }
    }

    if (render_sync) g_app.pfnDestroySyncKHR(g_app.dpy, render_sync);

    // Record GPU fence marking when blit_ctx finishes sampling game_tex[cur]
    if (has_fence) {
        if (g_app.blit_done_sync[cur]) {
            g_app.pfnDestroySyncKHR(g_app.dpy, g_app.blit_done_sync[cur]);
        }
        g_app.blit_done_sync[cur] = g_app.pfnCreateSyncKHR(g_app.dpy, EGL_SYNC_FENCE_KHR, NULL);
        if (g_es.Flush) g_es.Flush();
    } else if (g_es.Finish) {
        g_es.Finish();
    }

    // Ping-pong to the other FBO slot so gl4es NEVER overwrites the texture blit_ctx is sampling!
    const int next = cur ^ 1;
    g_app.fbo_idx = next;

    // Return to gl4es-exclusive context on pbuf_surf + game_fbo[next]
    eglMakeCurrent(g_app.dpy, g_app.pbuf_surf, g_app.pbuf_surf, g_app.ctx);
    if (g_app.blit_done_sync[next]) {
        if (g_app.pfnWaitSyncKHR) {
            g_app.pfnWaitSyncKHR(g_app.dpy, g_app.blit_done_sync[next], 0);
        } else if (g_app.pfnClientWaitSyncKHR) {
            g_app.pfnClientWaitSyncKHR(g_app.dpy, g_app.blit_done_sync[next], 0, EGL_FOREVER_KHR);
        }
        g_app.pfnDestroySyncKHR(g_app.dpy, g_app.blit_done_sync[next]);
        g_app.blit_done_sync[next] = NULL;
    }
    // Apply any deferred FBO resize cleanly AFTER present so the next frame renders at
    // the updated resolution without ever wiping the frame we just displayed!
    if (g_app.fbo_w != fw || g_app.fbo_h != fh) {
        create_or_resize_game_fbo(fw, fh);
    }
    if (g_app.game_fbo[g_app.fbo_idx]) g_es.BindFramebuffer(GL_FRAMEBUFFER, g_app.game_fbo[g_app.fbo_idx]);
}

static void android_gl_teardown(void) {
    if (g_app.dpy != EGL_NO_DISPLAY) {
        for (int i = 0; i < 2; i++) {
            if (g_app.blit_done_sync[i] && g_app.pfnDestroySyncKHR) {
                g_app.pfnDestroySyncKHR(g_app.dpy, g_app.blit_done_sync[i]);
                g_app.blit_done_sync[i] = NULL;
            }
        }
        // Tear down gl4es cleanly while g_app.ctx is current so reopen in same Android
        // process re-initializes a fresh glstate & FPE shader cache (zero blackscreen!).
        if (g_app.ctx != EGL_NO_CONTEXT && g_app.pbuf_surf != EGL_NO_SURFACE) {
            if (eglMakeCurrent(g_app.dpy, g_app.pbuf_surf, g_app.pbuf_surf, g_app.ctx)) {
                if (g_app.game_fbo[0] && g_es.DeleteFramebuffers) g_es.DeleteFramebuffers(2, g_app.game_fbo);
                if (g_app.game_tex[0] && g_es.DeleteTextures) g_es.DeleteTextures(2, g_app.game_tex);
                if (g_app.game_depth && g_es.DeleteRenderbuffers) g_es.DeleteRenderbuffers(1, &g_app.game_depth);
                if (g_app.gl4es_ready) {
                    close_gl4es();
                    g_app.gl4es_ready = false;
                }
            }
        } else if (g_app.gl4es_ready) {
            close_gl4es();
            g_app.gl4es_ready = false;
        }
        if (g_app.blit_ctx != EGL_NO_CONTEXT && g_app.pbuf_surf != EGL_NO_SURFACE && g_app.blit_prog) {
            if (eglMakeCurrent(g_app.dpy, g_app.pbuf_surf, g_app.pbuf_surf, g_app.blit_ctx)) {
                if (g_es.DeleteProgram) g_es.DeleteProgram(g_app.blit_prog);
            }
        }
        eglMakeCurrent(g_app.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (g_app.win_surf != EGL_NO_SURFACE) eglDestroySurface(g_app.dpy, g_app.win_surf);
        if (g_app.pbuf_surf != EGL_NO_SURFACE) eglDestroySurface(g_app.dpy, g_app.pbuf_surf);
        if (g_app.blit_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_app.dpy, g_app.blit_ctx);
        if (g_app.ctx != EGL_NO_CONTEXT) eglDestroyContext(g_app.dpy, g_app.ctx);
        eglTerminate(g_app.dpy);
    }
    if (g_app.cur_win) { ANativeWindow_release(g_app.cur_win); g_app.cur_win = NULL; }
    g_app.dpy = EGL_NO_DISPLAY;
    g_app.ctx = EGL_NO_CONTEXT;
    g_app.blit_ctx = EGL_NO_CONTEXT;
    g_app.win_surf = EGL_NO_SURFACE;
    g_app.pbuf_surf = EGL_NO_SURFACE;
    g_app.game_fbo[0] = g_app.game_fbo[1] = 0;
    g_app.game_tex[0] = g_app.game_tex[1] = 0;
    g_app.game_depth = g_app.blit_prog = 0;
    g_app.fbo_idx = g_app.fbo_w = g_app.fbo_h = 0;
    g_app.last_load_swap_us = 0;
    g_app.gl4es_ready = false;
}

// ---- Game Thread ----

static void* game_thread_main(void* arg) {
    (void)arg;
    LOGI("Game thread booting Westward Kingdoms...");
    atomic_store(&g_app.load_stage, 0);

    AAsset* img_asset = AAssetManager_open(g_app.asset_mgr, "wwk/exe/image.bin", AASSET_MODE_BUFFER);
    if (!img_asset) {
        on_android_error(NULL, "Missing APK asset wwk/exe/image.bin!");
        return NULL;
    }
    size_t img_sz = (size_t)AAsset_getLength(img_asset);
    uint8_t* img_buf = (uint8_t*)malloc(img_sz);
    if (!img_buf || (size_t)AAsset_read(img_asset, img_buf, img_sz) != img_sz) {
        free(img_buf);
        AAsset_close(img_asset);
        on_android_error(NULL, "Failed to read wwk/exe/image.bin");
        return NULL;
    }
    AAsset_close(img_asset);
    atomic_store(&g_app.load_stage, 1);

    g_app.arena = (uint8_t*)mmap(NULL, 1ull << 32, PROT_NONE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (g_app.arena == MAP_FAILED) {
        free(img_buf);
        g_app.arena = NULL;
        on_android_error(NULL, "mmap 4GB guest arena failed!");
        return NULL;
    }

    WWProcess* p = (WWProcess*)calloc(1, sizeof(WWProcess));
    g_app.proc = p;
    if (!ww_process_init(p, g_app.arena, "", g_app.save_dir, g_app.asset_mgr)) {
        free(img_buf);
        free(p);
        g_app.proc = NULL;
        munmap(g_app.arena, 1ull << 32);
        g_app.arena = NULL;
        on_android_error(NULL, "ww_process_init failed");
        return NULL;
    }
    p->touch_mode = true;
    p->hw_mouse_active = atomic_load(&g_app.hw_mouse_active);
    p->on_error = on_android_error;
    p->on_messagebox = on_android_messagebox;
    p->on_open_help = on_android_open_help;
    p->cb_user = &g_app;
    if (atomic_load(&g_app.muted)) wwk_al_set_muted(p, true);
    if (atomic_load(&g_app.paused)) ww_set_paused(p, true);
    ww_set_camera_pad_vec(p, (int16_t)atomic_load(&g_app.cam_pad_dx),
                          (int16_t)atomic_load(&g_app.cam_pad_dy));
    int spd = atomic_load(&g_app.cam_speed_pct);
    atomic_store(&p->cam_speed_pct, spd > 0 ? spd : 45);
    atomic_store(&p->wide_game_w, atomic_load(&g_app.wide_game_w));
    int rsc = atomic_load(&g_app.render_scale_pct);
    atomic_store(&p->render_scale_pct, (rsc == 75) ? 75 : 100);

    if (!ww_process_load_image(p, img_buf, img_sz)) {
        free(img_buf);
        ww_process_shutdown(p);
        free(p);
        g_app.proc = NULL;
        munmap(g_app.arena, 1ull << 32);
        g_app.arena = NULL;
        on_android_error(NULL, "ww_process_load_image failed");
        return NULL;
    }
    free(img_buf);
    atomic_store(&p->boot_stage, 2);
    atomic_store(&g_app.proc_alive, true);

    snprintf(g_crash_log_path, sizeof(g_crash_log_path), "%s/last_crash.txt", g_app.save_dir);
    g_in_crash_handler = 0;
    install_android_crash_handlers();

    int rc = 0;
    int caught_sig = sigsetjmp(g_crash_jb, 1);
    if (caught_sig == 0) {
        g_crash_jb_valid = 1;
        rc = ww_process_run(p);
        g_crash_jb_valid = 0;
    } else {
        g_crash_jb_valid = 0;
        rc = -caught_sig;
        snprintf(p->last_error, sizeof(p->last_error), "%s", g_crash_report);
        on_android_error(NULL, g_crash_report);
        // Remove crash file once live copyable dialog has been triggered
        if (g_crash_log_path[0]) unlink(g_crash_log_path);
    }

    if (p->last_error[0] == '\0' && rc != 0 && !atomic_load(&g_app.stop_requested)) {
        snprintf(p->last_error, sizeof(p->last_error),
                 "Westward Kingdoms exited unexpectedly (rc=%d, frame=%llu, gui=%s/%s, last_fn=0x%08x, last=%s!%s)",
                 rc, (unsigned long long)p->frame_count, p->root_gui_name, p->top_gui_name,
                 g_wwk_last_va, g_wwk_last_dll ? g_wwk_last_dll : "?",
                 g_wwk_last_sym ? g_wwk_last_sym : "?");
        on_android_error(NULL, p->last_error);
    } else if (p->last_error[0] == '\0' && !atomic_load(&g_app.stop_requested)) {
        atomic_store(&g_app.game_exited, true);
    }
    atomic_store(&g_app.proc_alive, false);
    LOGI("Westward Kingdoms exited rc=%d frames=%llu err='%s'",
         rc, (unsigned long long)p->frame_count, p->last_error);

    ww_process_shutdown(p);
    android_gl_teardown();
    free(p);
    g_app.proc = NULL;
    if (g_app.arena) {
        munmap(g_app.arena, 1ull << 32);
        g_app.arena = NULL;
    }
    return NULL;
}

static bool map_view_to_game(float vx, float vy, int32_t* gx, int32_t* gy) {
    int x = atomic_load(&g_app.vp_x);
    int y = atomic_load(&g_app.vp_y);
    int w = atomic_load(&g_app.vp_w);
    int h = atomic_load(&g_app.vp_h);
    int gw = (g_app.proc && g_app.proc->screen_w > 0) ? g_app.proc->screen_w : 1024;
    int gh = (g_app.proc && g_app.proc->screen_h > 0) ? g_app.proc->screen_h : 768;
    if (w <= 0 || h <= 0) { *gx = gw / 2; *gy = gh / 2; return false; }
    float nx = (vx - (float)x) / (float)w;
    float ny = (vy - (float)y) / (float)h;
    if (nx < 0.0f) nx = 0.0f;
    if (nx > 1.0f) nx = 1.0f;
    if (ny < 0.0f) ny = 0.0f;
    if (ny > 1.0f) ny = 1.0f;
    *gx = (int32_t)(nx * (float)(gw - 1) + 0.5f);
    *gy = (int32_t)(ny * (float)(gh - 1) + 0.5f);
    return true;
}

static void bind_activity_refs(JNIEnv* env, jobject thiz, jobject jassets) {
    jclass cls = (*env)->GetObjectClass(env, thiz);
    jmethodID m_msgbox = (*env)->GetMethodID(env, cls, "showMessageBox", "(Ljava/lang/String;Ljava/lang/String;I)I");
    jmethodID m_fatal  = (*env)->GetMethodID(env, cls, "showFatalError", "(Ljava/lang/String;)V");
    jmethodID m_help   = (*env)->GetMethodID(env, cls, "showControlsHelpDialog", "()V");
    jobject new_ref = (*env)->NewGlobalRef(env, thiz);

    pthread_mutex_lock(&g_app.jni_mu);
    if (g_app.activity_ref) (*env)->DeleteGlobalRef(env, g_app.activity_ref);
    g_app.activity_ref = new_ref;
    g_app.mid_msgbox = m_msgbox;
    g_app.mid_fatal_err = m_fatal;
    g_app.mid_open_help = m_help;
    g_app.asset_mgr = AAssetManager_fromJava(env, jassets);
    pthread_mutex_unlock(&g_app.jni_mu);
}

static void join_and_reset_threads(bool clear_pending_win) {
    if (g_app.game_thread_valid) {
        atomic_store(&g_app.stop_requested, true);
        atomic_store(&g_app.paused, false);
        if (g_app.proc) {
            ww_set_paused(g_app.proc, false);
            ww_request_quit(g_app.proc);
        }
        pthread_join(g_app.game_tid, NULL);
        g_app.game_thread_valid = false;
    }
    if (clear_pending_win) {
        pthread_mutex_lock(&g_app.win_mu);
        if (g_app.pending_win) { ANativeWindow_release(g_app.pending_win); g_app.pending_win = NULL; }
        g_app.win_changed = false;
        pthread_mutex_unlock(&g_app.win_mu);
    }

    atomic_store(&g_app.load_stage, 0);
    atomic_store(&g_app.game_exited, false);
    atomic_store(&g_app.in_messagebox, false);
    g_app.started = false;
}

// ---- JNI Exports (com.westwardkingdoms.recomp.MainActivity) ----

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
    (void)reserved;
    memset(&g_app, 0, sizeof(g_app));
    g_app.jvm = vm;
    g_app.dpy = EGL_NO_DISPLAY;
    g_app.ctx = EGL_NO_CONTEXT;
    g_app.blit_ctx = EGL_NO_CONTEXT;
    g_app.pbuf_surf = EGL_NO_SURFACE;
    g_app.win_surf = EGL_NO_SURFACE;
    pthread_mutex_init(&g_app.jni_mu, NULL);
    pthread_mutex_init(&g_app.win_mu, NULL);
    return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeStart(JNIEnv* env, jobject thiz, jobject jassets, jstring jsave) {
    bind_activity_refs(env, thiz, jassets);

    // Seamless re-attach when Activity recreates while game thread is still alive
    if (g_app.started && atomic_load(&g_app.proc_alive)) {
        LOGI("Re-attaching MainActivity to live Westward Kingdoms process");
        atomic_store(&g_app.paused, false);
        if (g_app.proc) {
            g_app.proc->android_asset_mgr = g_app.asset_mgr;
            ww_set_paused(g_app.proc, false);
        }
        return;
    }

    if (g_app.started || g_app.game_thread_valid) {
        join_and_reset_threads(false);
    }

    g_app.started = true;
    atomic_store(&g_app.stop_requested, false);
    atomic_store(&g_app.game_exited, false);
    atomic_store(&g_app.paused, false);
    atomic_store(&g_app.load_stage, 0);

    const char* sdir = (*env)->GetStringUTFChars(env, jsave, NULL);
    snprintf(g_app.save_dir, sizeof(g_app.save_dir), "%s", sdir ? sdir : "");
    if (sdir) (*env)->ReleaseStringUTFChars(env, jsave, sdir);

    if (pthread_create(&g_app.game_tid, NULL, game_thread_main, NULL) == 0) {
        g_app.game_thread_valid = true;
    }
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeDetachActivity(JNIEnv* env, jobject thiz) {
    (void)thiz;
    atomic_store(&g_app.paused, true);
    if (g_app.proc) ww_set_paused(g_app.proc, true);
    pthread_mutex_lock(&g_app.jni_mu);
    if (g_app.activity_ref) { (*env)->DeleteGlobalRef(env, g_app.activity_ref); g_app.activity_ref = NULL; }
    pthread_mutex_unlock(&g_app.jni_mu);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeSetSurface(JNIEnv* env, jobject thiz, jobject jsurface) {
    (void)thiz;
    ANativeWindow* nw = jsurface ? ANativeWindow_fromSurface(env, jsurface) : NULL;
    pthread_mutex_lock(&g_app.win_mu);
    if (g_app.pending_win) ANativeWindow_release(g_app.pending_win);
    g_app.pending_win = nw;
    g_app.win_changed = true;
    pthread_mutex_unlock(&g_app.win_mu);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeSetPaused(JNIEnv* env, jobject thiz, jboolean paused) {
    (void)env; (void)thiz;
    bool p = (paused != JNI_FALSE);
    atomic_store(&g_app.paused, p);
    if (g_app.proc) ww_set_paused(g_app.proc, p);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeSetAspectFill(JNIEnv* env, jobject thiz, jboolean fill) {
    (void)env; (void)thiz;
    atomic_store(&g_app.aspect_fill, fill != JNI_FALSE);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeSetMuted(JNIEnv* env, jobject thiz, jboolean muted) {
    (void)env; (void)thiz;
    bool m = (muted != JNI_FALSE);
    atomic_store(&g_app.muted, m);
    if (g_app.proc) wwk_al_set_muted(g_app.proc, m);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeSetImeInset(JNIEnv* env, jobject thiz, jint px) {
    (void)env; (void)thiz;
    atomic_store(&g_app.ime_inset_px, (int)px);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeSetHwMouse(JNIEnv* env, jobject thiz, jboolean active) {
    (void)env; (void)thiz;
    bool a = (active != JNI_FALSE);
    atomic_store(&g_app.hw_mouse_active, a);
    if (g_app.proc) {
        g_app.proc->hw_mouse_active = a;
        g_app.proc->touch_mode = !a;
    }
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeMouseMove(JNIEnv* env, jobject thiz, jfloat vx, jfloat vy, jboolean touching) {
    (void)env; (void)thiz;
    if (!atomic_load(&g_app.proc_alive) || !g_app.proc) return;
    int32_t gx, gy;
    if (map_view_to_game(vx, vy, &gx, &gy)) {
        ww_inject_mouse_move(g_app.proc, gx, gy, touching != JNI_FALSE);
    }
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeMouseButton(JNIEnv* env, jobject thiz, jint btn, jboolean down, jfloat vx, jfloat vy, jboolean shift) {
    (void)env; (void)thiz;
    if (!atomic_load(&g_app.proc_alive) || !g_app.proc) return;
    int32_t gx, gy;
    if (map_view_to_game(vx, vy, &gx, &gy)) {
        ww_inject_mouse_button(g_app.proc, (int)btn, down != JNI_FALSE, gx, gy, shift != JNI_FALSE);
    }
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeMouseWheel(JNIEnv* env, jobject thiz, jint delta, jfloat vx, jfloat vy) {
    (void)env; (void)thiz;
    if (!atomic_load(&g_app.proc_alive) || !g_app.proc) return;
    int32_t gx, gy;
    if (map_view_to_game(vx, vy, &gx, &gy)) {
        ww_inject_mouse_wheel(g_app.proc, (int32_t)delta, gx, gy);
    }
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeKey(JNIEnv* env, jobject thiz, jint vk, jboolean down) {
    (void)env; (void)thiz;
    if (!atomic_load(&g_app.proc_alive) || !g_app.proc) return;
    ww_inject_key(g_app.proc, (uint32_t)vk, down != JNI_FALSE);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeChar(JNIEnv* env, jobject thiz, jint ch) {
    (void)env; (void)thiz;
    if (!atomic_load(&g_app.proc_alive) || !g_app.proc) return;
    ww_inject_char(g_app.proc, (uint16_t)ch);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeSetCameraPadVec(JNIEnv* env, jobject thiz, jint dx, jint dy) {
    (void)env; (void)thiz;
    atomic_store(&g_app.cam_pad_dx, (int)dx);
    atomic_store(&g_app.cam_pad_dy, (int)dy);
    if (atomic_load(&g_app.proc_alive) && g_app.proc) ww_set_camera_pad_vec(g_app.proc, (int16_t)dx, (int16_t)dy);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeSetCameraSpeed(JNIEnv* env, jobject thiz, jint pct) {
    (void)env; (void)thiz;
    int clamped = (pct < 15) ? 15 : ((pct > 100) ? 100 : (int)pct);
    atomic_store(&g_app.cam_speed_pct, clamped);
    if (g_app.proc) atomic_store(&g_app.proc->cam_speed_pct, clamped);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeSetWideGameWidth(JNIEnv* env, jobject thiz, jint width) {
    (void)env; (void)thiz;
    int w = (int)width;
    if (w < 1024) w = 0;
    else if (w > 1600) w = 1600;
    w &= ~1;
    atomic_store(&g_app.wide_game_w, w);
    if (g_app.proc) atomic_store(&g_app.proc->wide_game_w, w);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeSetRenderScale(JNIEnv* env, jobject thiz, jint pct) {
    (void)env; (void)thiz;
    int s = ((int)pct == 75) ? 75 : 100;
    atomic_store(&g_app.render_scale_pct, s);
    if (g_app.proc) atomic_store(&g_app.proc->render_scale_pct, s);
}

JNIEXPORT jint JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeGetGameWidth(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    if (!g_app.proc || !atomic_load(&g_app.proc_alive)) return 1024;
    return (jint)(g_app.proc->screen_w > 0 ? g_app.proc->screen_w : 1024);
}

JNIEXPORT jstring JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeGetImeText(JNIEnv* env, jobject thiz) {
    (void)thiz;
    if (!g_app.proc || !atomic_load(&g_app.proc_alive)) {
        return (*env)->NewStringUTF(env, "");
    }
    return (*env)->NewStringUTF(env, g_app.proc->ime_text);
}

JNIEXPORT jboolean JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeIsPointInViewport(JNIEnv* env, jobject thiz, jfloat vx, jfloat vy) {
    (void)env; (void)thiz;
    int x = atomic_load(&g_app.vp_x);
    int y = atomic_load(&g_app.vp_y);
    int w = atomic_load(&g_app.vp_w);
    int h = atomic_load(&g_app.vp_h);
    if (w <= 0 || h <= 0) return JNI_TRUE;
    bool inside = (vx >= (float)x && vx <= (float)(x + w) &&
                   vy >= (float)y && vy <= (float)(y + h));
    return inside ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeIsPointInImeBox(JNIEnv* env, jobject thiz, jfloat vx, jfloat vy) {
    (void)env; (void)thiz;
    WWProcess* p = g_app.proc;
    if (!p || !atomic_load(&g_app.proc_alive) || !p->ime_visible) return JNI_FALSE;
    int32_t gx = 0, gy = 0;
    if (!map_view_to_game(vx, vy, &gx, &gy)) return JNI_FALSE;
    const int32_t pad = 18;
    bool hit = (gx >= p->ime_x - pad) && (gx <= p->ime_x + p->ime_w + pad) &&
               (gy >= p->ime_y - pad) && (gy <= p->ime_y + p->ime_h + pad);
    return hit ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeGetLoadProgress(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    int stage = atomic_load(&g_app.load_stage);
    int pct = (stage == 0) ? 5 : 15;
    WWProcess* p = g_app.proc;
    if (p && atomic_load(&g_app.proc_alive)) {
        int ps = atomic_load(&p->boot_stage);
        if (ps > stage) stage = ps;
        if (p->first_nonblack_presented || stage >= 5) {
            stage = 5;
            pct = 100;
        } else if (stage == 4) {
            int f = (int)p->frame_count;
            if (f > 15) f = 15;
            pct = 86 + (f * 12) / 15;
        } else {
            int loaded = atomic_load(&p->boot_assets_loaded);
            int span = (loaded * 65) / WWK_EXPECTED_BOOT_ASSETS;
            if (span > 65) span = 65;
            pct = 20 + span;
            if (loaded > 0 && stage < 3) stage = 3;
        }
    }
    return (jint)(((stage & 0xFF) << 8) | (pct & 0xFF));
}

JNIEXPORT jlong JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeGetFrameCount(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    if (!atomic_load(&g_app.proc_alive) || !g_app.proc) return -1;
    if (atomic_load(&g_app.in_messagebox)) return -2;
    WWProcess* p = g_app.proc;
    uint64_t hb = p->frame_count;
    // During synchronous 3D level loading (LoadingGui / GameLoadingGui), active VFS opens
    // prove the game thread is making forward progress even between SwapBuffers calls.
    if (strcmp(p->root_gui_name, "LoadingGui") == 0 ||
        strcmp(p->root_gui_name, "GameLoadingGui") == 0) {
        hb += (uint64_t)atomic_load(&p->vfs_io_ops);
    }
    return (jlong)hb;
}

JNIEXPORT jint JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeGetFpsX10(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    if (!atomic_load(&g_app.proc_alive) || !g_app.proc) return 0;
    return (jint)atomic_load(&g_app.proc->fps_x10);
}

JNIEXPORT jstring JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeGetStallInfo(JNIEnv* env, jobject thiz) {
    (void)thiz;
    char buf[512];
    if (!atomic_load(&g_app.proc_alive) || !g_app.proc || !g_app.arena) {
        snprintf(buf, sizeof(buf), "Game thread not running.");
    } else {
        WWProcess* p = g_app.proc;
        CpuContext* c = &p->cpu;
        uint32_t esp = c->esp;
        uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
        if (esp >= WW_STACK_BASE && esp + 16u < WW_STACK_TOP) {
            s0 = mem_rd32(c->mem, esp + 0u);
            s1 = mem_rd32(c->mem, esp + 4u);
            s2 = mem_rd32(c->mem, esp + 8u);
            s3 = mem_rd32(c->mem, esp + 12u);
        }
        snprintf(buf, sizeof(buf),
                 "frame=%llu gui=%s/%s last_fn=0x%08x\neax=0x%08x ecx=0x%08x esp=0x%08x\nstk: %08x %08x %08x %08x\nlast=%s!%s\nerr: %s",
                 (unsigned long long)p->frame_count, p->root_gui_name, p->top_gui_name,
                 g_wwk_last_va, c->eax, c->ecx, esp, s0, s1, s2, s3,
                 g_wwk_last_dll ? g_wwk_last_dll : "?", g_wwk_last_sym ? g_wwk_last_sym : "?",
                 p->last_error[0] ? p->last_error : "(none)");
        LOGE("WATCHDOG STALL: %s", buf);
    }
    return (*env)->NewStringUTF(env, buf);
}

JNIEXPORT jint JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeGetUiState(JNIEnv* env, jobject thiz) {
    (void)env; (void)thiz;
    // Sticky exit flag checked BEFORE proc == NULL so fast exits never race the UI poll loop!
    if (atomic_load(&g_app.game_exited)) return (jint)WW_STATE_QUIT;
    WWProcess* p = g_app.proc;
    if (!p || !atomic_load(&g_app.proc_alive)) return 0;
    return (jint)ww_get_ui_state(p);
}

JNIEXPORT void JNICALL
Java_com_westwardkingdoms_recomp_MainActivity_nativeShutdown(JNIEnv* env, jobject thiz) {
    (void)thiz;
    if (!g_app.started && !g_app.game_thread_valid) return;
    LOGI("Shutting down Westward Kingdoms cleanly for restart-safe exit");
    join_and_reset_threads(true);
    pthread_mutex_lock(&g_app.jni_mu);
    if (g_app.activity_ref) { (*env)->DeleteGlobalRef(env, g_app.activity_ref); g_app.activity_ref = NULL; }
    pthread_mutex_unlock(&g_app.jni_mu);
}
