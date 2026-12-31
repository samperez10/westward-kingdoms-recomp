#ifndef WWK_HOST_H
#define WWK_HOST_H

#include "wwk_runtime.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// Verified Westward_Kingdoms.exe PE section ranges (ImageBase 0x00400000, SizeOfImage 0x00693000)
#define WWK_TEXT_LO     0x00401000u
#define WWK_TEXT_HI     0x007ED000u
#define WWK_RDATA_LO    0x007ED000u
#define WWK_RDATA_HI    0x008D1000u
#define WWK_DATA_LO     0x008D1000u
#define WWK_DATA_HI     0x00A49000u
#define WWK_IMAGE_HI    0x00A93000u

// Shared verified WK Platform::windowSize (used by both wwk_hooks.c and wwk_gl.c!)
#define WWK_VA_WINDOW_W 0x00A0F904u
#define WWK_VA_WINDOW_H 0x00A0F908u

// Guest memory layout (4 GB PROT_NONE mmap arena; PE image 0x00400000..0x00A93000)
#define WW_STACK_BASE   0x05000000u
#define WW_STACK_SIZE   0x00400000u  // 4 MB guest stack
// Leave generous headroom above initial esp for CRT/startup probes
#define WW_STACK_TOP    (WW_STACK_BASE + WW_STACK_SIZE - 0x4000u)
#define WW_TEB_VA       0x05500000u
#define WW_HEAP_START   0x06000000u
#define WW_HEAP_LIMIT   0x3C000000u  // ~864 MB guest heap
#define WW_THUNK_BASE   0x7E000000u
#define WW_MAX_THUNKS   32768u

#define WW_SCREEN_W     1024
#define WW_SCREEN_H     768

#define WW_MAIN_HWND    0x00030002u

// UI state flags exposed to Android UI
#define WW_STATE_IME_VISIBLE     (1u << 0)
#define WW_STATE_IME_NUMERIC     (1u << 1)
#define WW_STATE_QUIT            (1u << 2)
#define WW_STATE_IN_GAME         (1u << 3)
#define WW_STATE_EDGE_SCROLL     (1u << 4)
#define WW_STATE_FIRST_FRAME     (1u << 5)
#define WW_STATE_PLACING_BLDG    (1u << 6)
#define WW_STATE_CAN_ROTATE_BLDG (1u << 7)
#define WW_STATE_HAS_SELECTION   (1u << 8)

struct WWProcess;
typedef void (*WWThunkHandler)(struct WWProcess* p);

typedef struct {
    char dll[64];
    char name[128];
    WWThunkHandler fn;   // Resolved once at registration for O(1) hot-path dispatch
    uint8_t fallback_arity;
} WWThunkEntry;

/* Synthetic PE32 module image (real MZ/PE + Export Directory for Torque's PE walker). */
#define WWK_MOD_MAX 32
typedef struct {
    uint32_t base;
    char name[64];
} WWModuleEntry;

typedef struct {
    bool used;
    FILE* fp;
    char path[512];
    bool writable;
} WWFileHandle;

#define WW_MAX_FILES  256
#define WW_MAX_FINDS  64
#define WW_MAX_EVENTS 64
#define WW_MAX_TLS    64

typedef struct {
    bool used;
    bool is_semaphore;
    bool signaled;
    bool manual_reset;
    int32_t sem_count;
    int32_t sem_max;
    char name[128];
} WWEventObj;

typedef struct {
    bool used;
    char dir_win[512];
    char pattern[256];
    char** names;
    bool* is_dirs;
    uint32_t* sizes;
    size_t count;
    size_t pos;
} WWFindHandle;

// Win32 message ring buffer
typedef struct {
    uint32_t hwnd;
    uint32_t msg;
    uint32_t wparam;
    uint32_t lparam;
    uint32_t time_ms;
    int32_t pt_x, pt_y;
} WWWinMsg;

#define WW_MSG_QUEUE_CAP 512

// Zero-allocation hot-path import ring (formatted only on crash/trap or trace)
#define WW_IMPORT_RING_LEN 32
#define WW_CALL_RING_LEN   64
typedef struct {
    const char* dll;
    const char* sym;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t arg2;
    uint32_t caller;
} WWImportRingEntry;

typedef void (*WWPresentCallback)(void* user, const uint32_t* rgba8888, int w, int h);
typedef bool (*WWWantReadbackCallback)(void* user, uint64_t frame);
typedef void (*WWErrorCallback)(void* user, const char* msg);
typedef int  (*WWMessageBoxCallback)(void* user, const char* caption, const char* text, uint32_t flags);
typedef void (*WWOpenHelpCallback)(void* user, const char* target);

typedef struct WWProcess {
    CpuContext cpu; // MUST be first field so (WWProcess*)ctx cast is valid!

    // Paths & VFS
    char assets_dir[512];
    char freelevels_dir[512];
    char save_dir[512];
    char cur_dir[512];
    void* android_asset_mgr; // AAssetManager* on Android, NULL on host
    void* vfs_index;

    // Timing & Determinism
    uint64_t boot_us;
    uint64_t paused_us;
    uint64_t pause_start_us;
    uint64_t headless_tick_us;
    uint64_t seed;
    bool paused;
    bool headless_fast;
    bool headless_no_readback;
    bool trace_imports;
    bool trace_gl;
    bool trace_al;
    bool trace_vfs;

    // Guest heap (power-of-2 freelist)
    uint32_t heap_next;
    uint32_t free_blocks[27];

    // Dynamic thunks (GetProcAddress & PE export table)
    WWThunkEntry thunks[WW_MAX_THUNKS];
    uint32_t thunk_count;

    WWModuleEntry modules[WWK_MOD_MAX];
    uint32_t module_count;

    // Win32 handles & TLS
    WWFileHandle files[WW_MAX_FILES];
    WWFindHandle finds[WW_MAX_FINDS];
    WWEventObj events[WW_MAX_EVENTS];
    uint32_t tls_values[WW_MAX_TLS];
    bool tls_used[WW_MAX_TLS];

    // Window & input state
    uint32_t main_hwnd;
    uint32_t wndproc_va;
    uint32_t wnd_user_data;
    uint32_t wnd_style;
    uint32_t wnd_ex_style;
    uint32_t capture_hwnd;
    int32_t screen_w, screen_h;
    int32_t mouse_x, mouse_y;
    bool touch_down;
    bool touch_mode;
    bool hw_mouse_active;
    uint32_t mouse_buttons;  // MK_LBUTTON=1, MK_RBUTTON=2, MK_SHIFT=4, MK_CONTROL=8
    bool cursor_visible;
    bool shift_down;
    bool ctrl_down;
    bool alt_down;
    uint8_t key_state[256];  // Virtual-key state table for GetKeyState / GetAsyncKeyState

    // Win32 message queue
    WWWinMsg msg_q[WW_MSG_QUEUE_CAP];
    uint32_t msg_head, msg_tail, msg_count;
    uint64_t btn_down_paced_frame;

    // Frame / presentation state
    bool frame_presented;
    bool first_nonblack_presented;
    uint64_t frame_count;
    uint32_t max_frames;     // Host headless limit (0 = unlimited)
    uint64_t fps_window_start_us;
    uint32_t fps_window_frames;
    atomic_int fps_x10;      // Measured FPS * 10 (e.g. 600 = 60.0 FPS)

    // Callbacks
    WWPresentCallback on_present;
    WWWantReadbackCallback want_readback;
    WWErrorCallback on_error;
    WWMessageBoxCallback on_messagebox;
    WWOpenHelpCallback on_open_help;
    void* cb_user;

    // Boot progress (drives Android startup splash bar)
    atomic_int boot_stage;
    atomic_int boot_assets_loaded;
    atomic_ullong vfs_io_ops;

    // Lifecycle
    atomic_bool quit_requested;
    bool exited;
    int exit_code;
    jmp_buf exit_jb;
    bool exit_jb_valid;
    jmp_buf worker_jb;
    bool worker_jb_valid;

    // Subsystem opaque states
    void* gl_state;
    void* gdi_state;
    void* audio_state;

    // UI / IME / gameplay gating state
    bool muted;
    bool ime_visible;
    bool ime_numeric;
    uint32_t ime_box_va;
    int32_t ime_x, ime_y, ime_w, ime_h;
    char ime_text[256];
    uint64_t last_menu_frame;
    uint64_t last_gameplay_frame;
    bool in_gameplay_gui;
    bool placing_building;
    bool can_rotate_building;
    bool has_selection;
    char root_gui_name[64];
    char top_gui_name[64];
    int32_t canvas_layers;

    // In-game Hor+ widescreen target width (0 = Classic 4:3 1024x768; e.g. 1366 = 16:9 Wide)
    atomic_int wide_game_w;
    // GPU internal render scale percent (100 = native, 75 = Perf Mode for older mobile GPUs)
    atomic_int render_scale_pct;

    // Last error message
    char last_error[384];

    // Android virtual 360° analog camera pad (-1000..1000 per axis) & speed scale (28/45/70%)
    atomic_int cam_pad_dx;
    atomic_int cam_pad_dy;
    atomic_int cam_speed_pct;
    uint8_t cam_pad_keys_mask; // Active WASD bits synthesized if needed
} WWProcess;

// Global crash diagnostics (zero-snprintf hot path)
extern uint32_t g_wwk_last_va;
extern const char* g_wwk_last_dll;
extern const char* g_wwk_last_sym;
extern WWImportRingEntry g_wwk_import_ring[WW_IMPORT_RING_LEN];
extern unsigned g_wwk_import_ring_pos;
extern uint32_t g_wwk_call_ring[WW_CALL_RING_LEN];
extern unsigned g_wwk_call_pos;
extern uint32_t g_wwk_esp_now;
extern uint32_t g_wwk_esp_high;
extern unsigned g_wwk_import_count;
void wwk_dump_import_ring(FILE* out);
void wwk_dump_call_ring(FILE* out);
void wwk_dump_guest_backtrace(const CpuContext* ctx, FILE* out);

// Process lifecycle
bool ww_process_init(WWProcess* p, uint8_t* arena, const char* assets_dir,
                     const char* save_dir, void* android_asset_mgr);
bool ww_process_load_image(WWProcess* p, const void* image_data, size_t image_size);
int  ww_process_run(WWProcess* p);
void ww_process_shutdown(WWProcess* p);
void wwk_exit_unwind(WWProcess* p, int code);

// Guest memory & heap helpers
uint32_t ww_heap_alloc(WWProcess* p, uint32_t bytes, bool zero);
uint32_t ww_heap_realloc(WWProcess* p, uint32_t ptr, uint32_t bytes, bool zero);
uint32_t ww_heap_size(WWProcess* p, uint32_t ptr);
bool     ww_heap_free(WWProcess* p, uint32_t ptr);
uint32_t ww_register_thunk(WWProcess* p, const char* dll, const char* name);

// ABI helpers shared across runtime modules
static inline uint32_t arg_u32(const CpuContext* c, uint32_t idx) {
    return mem_rd32(c->mem, c->esp + 4u + idx * 4u);
}

static inline float arg_f32(const CpuContext* c, uint32_t idx) {
    uint32_t bits = mem_rd32(c->mem, c->esp + 4u + idx * 4u);
    float v;
    memcpy(&v, &bits, 4);
    return v;
}

static inline double arg_f64(const CpuContext* c, uint32_t slot_idx) {
    uint64_t bits = mem_rd64(c->mem, c->esp + 4u + slot_idx * 4u);
    double v;
    memcpy(&v, &bits, 8);
    return v;
}

static inline void ret_stdcall(CpuContext* c, uint32_t nargs, uint32_t ret_val) {
    c->eax = ret_val;
    c->esp += 4u + nargs * 4u;
}

static inline void ret_cdecl(CpuContext* c, uint32_t ret_val) {
    c->eax = ret_val;
    c->esp += 4u;
}

void read_cstr(CpuContext* c, uint32_t va, char* out, size_t cap);
void read_wstr(CpuContext* c, uint32_t va, char* out, size_t cap);
uint32_t write_cstr(CpuContext* c, uint32_t va, uint32_t cap, const char* s);
WWFileHandle* get_file(WWProcess* p, uint32_t h);
bool wwk_win32_ext_call(WWProcess* p, const char* sym);

uint32_t ww_module_load(WWProcess* p, const char* dll);
const char* ww_module_name(WWProcess* p, uint32_t base);
bool ww_guest_protect_rw(WWProcess* p, uint32_t va, uint32_t size);
bool ww_dispatch_external(WWProcess* p, uint32_t va);

// Timing
uint64_t ww_now_us(WWProcess* p);
uint32_t ww_now_ms(WWProcess* p);
void     ww_set_paused(WWProcess* p, bool paused);

// VFS
bool  ww_vfs_init(WWProcess* p);
void  ww_vfs_mount_freelevels(WWProcess* p, const char* freelevels_dir);
void  ww_vfs_shutdown(WWProcess* p);
FILE* ww_vfs_open_read(WWProcess* p, const char* win_path, size_t* out_size);
FILE* ww_vfs_open_write(WWProcess* p, const char* win_path, bool create_always, bool append);
bool  ww_vfs_read_all(WWProcess* p, const char* win_path, uint8_t** out_buf, size_t* out_size);
bool  ww_vfs_exists(WWProcess* p, const char* win_path, bool* is_dir);
bool  ww_vfs_mkdir(WWProcess* p, const char* win_path);
bool  ww_vfs_delete(WWProcess* p, const char* win_path);
bool  ww_vfs_move(WWProcess* p, const char* src_win, const char* dst_win);
bool  ww_vfs_copy(WWProcess* p, const char* src_win, const char* dst_win);
void  ww_vfs_resolve_writable(WWProcess* p, const char* win_path, char* out, size_t cap);
bool  ww_vfs_list_dir(WWProcess* p, const char* win_dir, const char* pattern, WWFindHandle* out);

// Win32 message queue & input injection (thread-safe)
void ww_post_msg(WWProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp);
bool ww_peek_msg(WWProcess* p, WWWinMsg* out, bool remove);
void ww_pump_messages(WWProcess* p);
void ww_inject_mouse_move(WWProcess* p, int32_t gx, int32_t gy, bool touching);
void ww_inject_mouse_button(WWProcess* p, int btn, bool down, int32_t gx, int32_t gy, bool shift);
void ww_inject_mouse_wheel(WWProcess* p, int32_t delta, int32_t gx, int32_t gy);
void ww_inject_key(WWProcess* p, uint32_t vk, bool down);
void ww_inject_char(WWProcess* p, uint16_t ch);
void ww_set_camera_pad_vec(WWProcess* p, int16_t dx, int16_t dy);
void ww_request_quit(WWProcess* p);

// Import handlers by DLL
bool ww_win32_call(WWProcess* p, const char* dll, const char* sym);
bool ww_gdi_call(WWProcess* p, const char* dll, const char* sym);

// OpenGL 1.x / GLU / WGL bridge
void wwk_gl_init(WWProcess* p);
void wwk_gl_shutdown(WWProcess* p);
void wwk_gl_present(WWProcess* p);
WWThunkHandler wwk_gl_resolve_handler(const char* sym, uint8_t* out_fallback_arity);
bool wwk_gl_dynamic_call(WWProcess* p, const char* dll, const char* sym);

// OpenAL 1.1 -> miniaudio bridge
void  wwk_al_init(WWProcess* p);
void  wwk_al_shutdown(WWProcess* p);
void  wwk_al_set_paused(WWProcess* p, bool paused);
void  wwk_al_set_muted(WWProcess* p, bool muted);
float wwk_al_mix_headless(WWProcess* p, uint32_t frame_count);
WWThunkHandler wwk_al_resolve_handler(const char* sym);
bool  wwk_al_dynamic_call(WWProcess* p, const char* dll, const char* sym);

// GDI lifecycle
void     ww_gdi_init(WWProcess* p);
void     ww_gdi_shutdown(WWProcess* p);
uint32_t ww_gdi_get_window_dc(WWProcess* p, uint32_t hwnd);
void     ww_gdi_free_dc(WWProcess* p, uint32_t hdc);

// Guest calling helpers
void ww_call_guest_stdcall4(WWProcess* p, uint32_t fn_va, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3);

// Engine hooks & UI state introspection (runtime/wwk_hooks.c)
void     wwk_hooks_reset(void);
void     wwk_hooks_pre_render(WWProcess* p);
void     wwk_hooks_apply_camera_pad(WWProcess* p);
void     wwk_hooks_tick(WWProcess* p);
bool     wwk_hooks_va_readable(const WWProcess* p, uint32_t va, uint32_t sz);
float    wwk_hooks_get_fov_deg(WWProcess* p);
uint32_t ww_get_ui_state(WWProcess* p);

#ifdef __cplusplus
}
#endif

#endif // WWK_HOST_H
