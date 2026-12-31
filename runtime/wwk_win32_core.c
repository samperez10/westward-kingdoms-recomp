#define _GNU_SOURCE
#include "wwk_host.h"
#include "wwk_images.h"
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#ifdef WW_ANDROID_APP
#include <android/log.h>
#define W32_LOG(...) __android_log_print(ANDROID_LOG_INFO, "WWKWin32", __VA_ARGS__)
#else
#define W32_LOG(...) ((void)0)
#endif

static pthread_mutex_t g_msg_lock = PTHREAD_MUTEX_INITIALIZER;

void read_cstr(CpuContext* c, uint32_t va, char* out, size_t cap) {
    size_t i = 0;
    if (va) {
        while (i + 1 < cap) {
            uint8_t b = mem_rd8(c->mem, va + (uint32_t)i);
            if (!b) break;
            out[i++] = (char)b;
        }
    }
    out[i] = '\0';
}

void read_wstr(CpuContext* c, uint32_t va, char* out, size_t cap) {
    size_t i = 0;
    if (va) {
        while (i + 1 < cap) {
            uint16_t ch = mem_rd16(c->mem, va + (uint32_t)i * 2u);
            if (!ch) break;
            out[i++] = (ch < 0x80u) ? (char)ch : '?';
        }
    }
    out[i] = '\0';
}

uint32_t write_cstr(CpuContext* c, uint32_t va, uint32_t cap, const char* s) {
    if (!va || !cap) return 0;
    uint32_t n = 0;
    while (s[n] && n + 1 < cap) {
        mem_wr8(c->mem, va + n, (uint8_t)s[n]);
        n++;
    }
    mem_wr8(c->mem, va + n, 0u);
    return n;
}

static uint32_t write_wstr(CpuContext* c, uint32_t va, uint32_t cap, const char* s) {
    if (!va || !cap) return 0;
    uint32_t n = 0;
    while (s[n] && n + 1 < cap) {
        mem_wr16(c->mem, va + n * 2u, (uint8_t)s[n]);
        n++;
    }
    mem_wr16(c->mem, va + n * 2u, 0u);
    return n;
}

// ---------------- Timing (Deterministic from Frame 0 in Headless Mode) ----------------
static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)(ts.tv_nsec / 1000);
}

uint64_t ww_now_us(WWProcess* p) {
    if (p->headless_fast) {
        // Deterministic from frame 0 (no wall-clock leak at startup!)
        return p->frame_count * 16667ull + p->headless_tick_us;
    }
    uint64_t now = p->paused ? p->pause_start_us : monotonic_us();
    uint64_t rel = (now > p->boot_us + p->paused_us) ? (now - p->boot_us - p->paused_us) : 0;
    return rel;
}

uint32_t ww_now_ms(WWProcess* p) {
    return (uint32_t)(ww_now_us(p) / 1000ull);
}

void ww_set_paused(WWProcess* p, bool paused) {
    if (p->paused == paused) return;
    if (paused) {
        p->pause_start_us = monotonic_us();
        p->paused = true;
    } else {
        uint64_t dt = monotonic_us() - p->pause_start_us;
        p->paused_us += dt;
        p->paused = false;
    }
    wwk_al_set_paused(p, paused);
}

void recomp_rdtsc(CpuContext* ctx) {
    static uint64_t ticks;
    ticks += 1000ull;
    ctx->eax = (uint32_t)ticks;
    ctx->edx = (uint32_t)(ticks >> 32);
}

// ---------------- Clean Noreturn Unwind (Gate 1) ----------------
void wwk_exit_unwind(WWProcess* p, int code) {
    p->exited = true;
    p->exit_code = code;
    if (p->exit_jb_valid) {
        longjmp(p->exit_jb, 1);
    }
    exit(code);
}

// ---------------- Guest Heap (power-of-2 freelist) ----------------
static uint32_t heap_bucket(uint32_t total) {
    uint32_t b = 4; // min 16 bytes
    uint32_t sz = 16;
    while (sz < total && b < 26) { sz <<= 1; b++; }
    return b;
}

uint32_t ww_heap_alloc(WWProcess* p, uint32_t bytes, bool zero) {
    if (bytes == 0) bytes = 16;
    uint32_t total = bytes + 16u;
    uint32_t b = heap_bucket(total);
    uint32_t bsz = 1u << b;
    uint32_t hdr_va = 0;

    if (p->free_blocks[b]) {
        hdr_va = p->free_blocks[b];
        p->free_blocks[b] = mem_rd32(p->cpu.mem, hdr_va + 8u);
    } else {
        uint32_t aligned = (p->heap_next + 15u) & ~15u;
        if (aligned + bsz > WW_HEAP_LIMIT) return 0;
        hdr_va = aligned;
        p->heap_next = aligned + bsz;
    }
    mem_wr32(p->cpu.mem, hdr_va + 0u, b);
    mem_wr32(p->cpu.mem, hdr_va + 4u, bytes);
    mem_wr32(p->cpu.mem, hdr_va + 8u, 0x57574850u); // 'WWHP' live magic
    mem_wr32(p->cpu.mem, hdr_va + 12u, bsz);
    uint32_t user_va = hdr_va + 16u;
    if (zero) memset(p->cpu.mem + user_va, 0, bytes);
    return user_va;
}

uint32_t ww_heap_size(WWProcess* p, uint32_t ptr) {
    if (ptr < WW_HEAP_START + 16u || ptr >= WW_HEAP_LIMIT) return 0;
    uint32_t hdr_va = ptr - 16u;
    if (mem_rd32(p->cpu.mem, hdr_va + 8u) != 0x57574850u) return 0;
    return mem_rd32(p->cpu.mem, hdr_va + 4u);
}

bool ww_heap_free(WWProcess* p, uint32_t ptr) {
    if (!ptr) return true;
    if (ptr < WW_HEAP_START + 16u || ptr >= WW_HEAP_LIMIT) return true;
    uint32_t hdr_va = ptr - 16u;
    if (mem_rd32(p->cpu.mem, hdr_va + 8u) != 0x57574850u) return true;
    uint32_t b = mem_rd32(p->cpu.mem, hdr_va + 0u);
    if (b >= 27u) return true;
    mem_wr32(p->cpu.mem, hdr_va + 8u, p->free_blocks[b]);
    p->free_blocks[b] = hdr_va;
    return true;
}

uint32_t ww_heap_realloc(WWProcess* p, uint32_t ptr, uint32_t bytes, bool zero) {
    if (!ptr) return ww_heap_alloc(p, bytes, zero);
    if (bytes == 0) { ww_heap_free(p, ptr); return 0; }
    uint32_t old_sz = ww_heap_size(p, ptr);
    uint32_t hdr_va = ptr - 16u;
    if (ptr >= WW_HEAP_START + 16u && ptr < WW_HEAP_LIMIT &&
        mem_rd32(p->cpu.mem, hdr_va + 8u) == 0x57574850u) {
        uint32_t bsz = mem_rd32(p->cpu.mem, hdr_va + 12u);
        if (bytes + 16u <= bsz) {
            if (zero && bytes > old_sz) memset(p->cpu.mem + ptr + old_sz, 0, bytes - old_sz);
            mem_wr32(p->cpu.mem, hdr_va + 4u, bytes);
            return ptr;
        }
    }
    uint32_t np = ww_heap_alloc(p, bytes, zero);
    if (!np) return 0;
    uint32_t copy_n = old_sz < bytes ? old_sz : bytes;
    if (copy_n) memcpy(p->cpu.mem + np, p->cpu.mem + ptr, copy_n);
    ww_heap_free(p, ptr);
    return np;
}

// ---------------- Dynamic Thunks (O(1) Direct Handler Cache) ----------------
static bool dll_is_gl(const char* dll) {
    return !strcasecmp(dll, "opengl32") || !strcasecmp(dll, "opengl32.dll") ||
           !strcasecmp(dll, "glu32") || !strcasecmp(dll, "glu32.dll") ||
           !strcasecmp(dll, "opengl2d3d") || !strcasecmp(dll, "opengl2d3d.dll") ||
           !strcasecmp(dll, "glu2d3d") || !strcasecmp(dll, "glu2d3d.dll");
}

static bool dll_is_al(const char* dll) {
    return !strcasecmp(dll, "openal32") || !strcasecmp(dll, "openal32.dll") ||
           !strcasecmp(dll, "wrap_oal") || !strcasecmp(dll, "wrap_oal.dll");
}

uint32_t ww_register_thunk(WWProcess* p, const char* dll, const char* name) {
    for (uint32_t i = 0; i < p->thunk_count; i++) {
        if (strcasecmp(p->thunks[i].dll, dll) == 0 && strcmp(p->thunks[i].name, name) == 0) {
            return WW_THUNK_BASE + i * 16u;
        }
    }
    if (p->thunk_count >= WW_MAX_THUNKS) return 0;
    uint32_t idx = p->thunk_count++;
    WWThunkEntry* e = &p->thunks[idx];
    snprintf(e->dll, sizeof(e->dll), "%s", dll);
    snprintf(e->name, sizeof(e->name), "%s", name);
    e->fn = NULL;
    e->fallback_arity = 0xFFu;
    if (dll_is_gl(dll)) {
        e->fn = wwk_gl_resolve_handler(name, &e->fallback_arity);
    } else if (dll_is_al(dll)) {
        e->fn = wwk_al_resolve_handler(name);
    }
    return WW_THUNK_BASE + idx * 16u;
}

bool ww_dispatch_external(WWProcess* p, uint32_t va) {
    if (va >= WW_THUNK_BASE && va < WW_THUNK_BASE + p->thunk_count * 16u) {
        uint32_t idx = (va - WW_THUNK_BASE) / 16u;
        const WWThunkEntry* e = &p->thunks[idx];
        if (__builtin_expect(e->fn != NULL, 1)) {
            // Fast O(1) direct dispatch (zero string compares!)
            g_wwk_last_dll = e->dll;
            g_wwk_last_sym = e->name;
            e->fn(p);
            return true;
        }
        recomp_import_call(&p->cpu, va, e->dll, e->name);
        return true;
    }
    return false;
}

static void ww_post_msg_locked(WWProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (p->msg_count < WW_MSG_QUEUE_CAP) {
        WWWinMsg* m = &p->msg_q[p->msg_tail];
        m->hwnd = hwnd ? hwnd : p->main_hwnd;
        m->msg = msg;
        m->wparam = wp;
        m->lparam = lp;
        m->time_ms = ww_now_ms(p);
        m->pt_x = p->mouse_x;
        m->pt_y = p->mouse_y;
        p->msg_tail = (p->msg_tail + 1u) % WW_MSG_QUEUE_CAP;
        p->msg_count++;
    }
}

// ---------------- Message Queue & Input Injection ----------------
void ww_post_msg(WWProcess* p, uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    pthread_mutex_lock(&g_msg_lock);
    ww_post_msg_locked(p, hwnd, msg, wp, lp);
    pthread_mutex_unlock(&g_msg_lock);
}

bool ww_peek_msg(WWProcess* p, WWWinMsg* out, bool remove) {
    bool ok = false;
    pthread_mutex_lock(&g_msg_lock);
    if (p->msg_count > 0) {
        *out = p->msg_q[p->msg_head];
        if (remove) {
            p->msg_head = (p->msg_head + 1u) % WW_MSG_QUEUE_CAP;
            p->msg_count--;
        }
        ok = true;
    }
    pthread_mutex_unlock(&g_msg_lock);
    return ok;
}

void ww_call_guest_stdcall4(WWProcess* p, uint32_t fn_va, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    CpuContext* c = &p->cpu;
    uint32_t saved_eax = c->eax, saved_ecx = c->ecx, saved_edx = c->edx;
    uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi, saved_ebp = c->ebp;
    uint32_t saved_esp = c->esp;
    push32(c, a3);
    push32(c, a2);
    push32(c, a1);
    push32(c, a0);
    push32(c, 0x7EFFFF02u);
    recomp_dispatch(c, fn_va);
    c->eax = saved_eax; c->ecx = saved_ecx; c->edx = saved_edx;
    c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi; c->ebp = saved_ebp;
    c->esp = saved_esp;
}

void ww_pump_messages(WWProcess* p) {
    if (!p->wndproc_va) return;
    WWWinMsg m;
    int budget = 32;
    while (budget-- > 0 && ww_peek_msg(p, &m, true)) {
        if (m.msg == 0x0012u) { // WM_QUIT
            atomic_store(&p->quit_requested, true);
            break;
        }
        ww_call_guest_stdcall4(p, p->wndproc_va, m.hwnd, m.msg, m.wparam, m.lparam);
        // Pace button-down across frame boundaries so instant touch taps (MOVE+DOWN+UP)
        // execute at least one full game tick with the button pressed before UP arrives.
        if (m.msg == 0x0201u || m.msg == 0x0204u) {
            break;
        }
    }
}

static inline uint32_t pack_lparam_xy(int32_t x, int32_t y) {
    return ((uint32_t)(uint16_t)(int16_t)x) | (((uint32_t)(uint16_t)(int16_t)y) << 16);
}

void ww_inject_mouse_move(WWProcess* p, int32_t gx, int32_t gy, bool touching) {
    pthread_mutex_lock(&g_msg_lock);
    int32_t sw = p->screen_w > 0 ? p->screen_w : WW_SCREEN_W;
    int32_t sh = p->screen_h > 0 ? p->screen_h : WW_SCREEN_H;
    // On pure touch release during active gameplay, silently park the idle pointer at screen
    // center so Torque's PC mouse edge-scroll (PlayGui::handleCameraMove) never stays latched
    // at a map edge. Skip in menus/modal dialogs (no edge-scroll exists; preserves button hover
    // & focus cleanly) and while placing a building blueprint (keeps ghost right where aimed).
    if (!touching && p->touch_mode && !p->hw_mouse_active && p->in_gameplay_gui && !p->placing_building) {
        gx = sw / 2;
        gy = sh / 2;
    }
    if (gx < 0) gx = 0;
    if (gx >= sw) gx = sw - 1;
    if (gy < 0) gy = 0;
    if (gy >= sh) gy = sh - 1;
    p->mouse_x = gx;
    p->mouse_y = gy;
    p->touch_down = touching;
    ww_post_msg_locked(p, p->main_hwnd, 0x0200u, p->mouse_buttons, pack_lparam_xy(gx, gy));
    pthread_mutex_unlock(&g_msg_lock);
}

void ww_inject_mouse_button(WWProcess* p, int btn, bool down, int32_t gx, int32_t gy, bool shift) {
    pthread_mutex_lock(&g_msg_lock);
    int32_t sw = p->screen_w > 0 ? p->screen_w : WW_SCREEN_W;
    int32_t sh = p->screen_h > 0 ? p->screen_h : WW_SCREEN_H;
    if (gx < 0) gx = 0;
    if (gx >= sw) gx = sw - 1;
    if (gy < 0) gy = 0;
    if (gy >= sh) gy = sh - 1;
    p->mouse_x = gx;
    p->mouse_y = gy;
    p->touch_down = down;
    if (shift) { p->mouse_buttons |= 0x04u; p->key_state[0x10] = 0x80u; p->shift_down = true; }
    else       { p->mouse_buttons &= ~0x04u; p->key_state[0x10] = 0u; p->shift_down = false; }
    uint32_t msg = 0;
    if (btn == 1) {
        if (down) p->mouse_buttons |= 0x01u; else p->mouse_buttons &= ~0x01u;
        p->key_state[0x01] = down ? 0x80u : 0u;
        msg = down ? 0x0201u : 0x0202u;
    } else if (btn == 2) {
        if (down) p->mouse_buttons |= 0x02u; else p->mouse_buttons &= ~0x02u;
        p->key_state[0x02] = down ? 0x80u : 0u;
        msg = down ? 0x0204u : 0x0205u;
    }
    if (msg) ww_post_msg_locked(p, p->main_hwnd, msg, p->mouse_buttons, pack_lparam_xy(gx, gy));
    pthread_mutex_unlock(&g_msg_lock);
}

void ww_inject_mouse_wheel(WWProcess* p, int32_t delta, int32_t gx, int32_t gy) {
    pthread_mutex_lock(&g_msg_lock);
    uint32_t wp = ((uint32_t)(uint16_t)(int16_t)delta << 16) | (p->mouse_buttons & 0xFFFFu);
    ww_post_msg_locked(p, p->main_hwnd, 0x020Au, wp, pack_lparam_xy(gx, gy));
    pthread_mutex_unlock(&g_msg_lock);
}

static uint32_t vk_to_scancode(uint32_t vk) {
    switch (vk) {
        case 0x1Bu: return 0x01u; // ESC
        case '1': return 0x02u; case '2': return 0x03u; case '3': return 0x04u;
        case '4': return 0x05u; case '5': return 0x06u; case '6': return 0x07u;
        case '7': return 0x08u; case '8': return 0x09u; case '9': return 0x0Au;
        case '0': return 0x0Bu;
        case 0xBDu: return 0x0Cu; // OEM_MINUS ('-')
        case 0xBBu: return 0x0Du; // OEM_PLUS ('=')
        case 0x08u: return 0x0Eu; // BACK
        case 0x09u: return 0x0Fu; // TAB
        case 'Q': return 0x10u; case 'W': return 0x11u; case 'E': return 0x12u;
        case 'R': return 0x13u; case 'T': return 0x14u; case 'Y': return 0x15u;
        case 'U': return 0x16u; case 'I': return 0x17u; case 'O': return 0x18u;
        case 'P': return 0x19u;
        case 0x0Du: return 0x1Cu; // RETURN
        case 0x11u: return 0x1Du; // CTRL
        case 'A': return 0x1Eu; case 'S': return 0x1Fu; case 'D': return 0x20u;
        case 'F': return 0x21u; case 'G': return 0x22u; case 'H': return 0x23u;
        case 'J': return 0x24u; case 'K': return 0x25u; case 'L': return 0x26u;
        case 0x10u: return 0x2Au; // SHIFT
        case 'Z': return 0x2Cu; case 'X': return 0x2Du; case 'C': return 0x2Eu;
        case 'V': return 0x2Fu; case 'B': return 0x30u; case 'N': return 0x31u;
        case 'M': return 0x32u;
        case 0x12u: return 0x38u; // ALT
        case 0x20u: return 0x39u; // SPACE
        case 0x70u: return 0x3Bu; // F1
        case 0x71u: return 0x3Cu; // F2
        case 0x72u: return 0x3Du; // F3
        case 0x73u: return 0x3Eu; // F4
        case 0x74u: return 0x3Fu; // F5
        case 0x75u: return 0x40u; // F6
        case 0x76u: return 0x41u; // F7
        case 0x77u: return 0x42u; // F8
        case 0x78u: return 0x43u; // F9
        case 0x79u: return 0x44u; // F10
        case 0x7Au: return 0x57u; // F11
        case 0x7Bu: return 0x58u; // F12
        case 0x68u: return 0x48u; // NUMPAD8
        case 0x6Du: return 0x4Au; // SUBTRACT
        case 0x64u: return 0x4Bu; // NUMPAD4
        case 0x66u: return 0x4Du; // NUMPAD6
        case 0x6Bu: return 0x4Eu; // ADD
        case 0x62u: return 0x50u; // NUMPAD2
        case 0x26u: return 0x48u | 0x100u; // UP
        case 0x21u: return 0x49u | 0x100u; // PRIOR (PageUp)
        case 0x25u: return 0x4Bu | 0x100u; // LEFT
        case 0x27u: return 0x4Du | 0x100u; // RIGHT
        case 0x28u: return 0x50u | 0x100u; // DOWN
        case 0x22u: return 0x51u | 0x100u; // NEXT (PageDown)
        case 0x24u: return 0x47u | 0x100u; // HOME
        case 0x23u: return 0x4Fu | 0x100u; // END
        case 0x2Eu: return 0x53u | 0x100u; // DELETE
        default: return 0u;
    }
}

void ww_inject_key(WWProcess* p, uint32_t vk, bool down) {
    pthread_mutex_lock(&g_msg_lock);
    if (vk < 256u) p->key_state[vk] = down ? 0x80u : 0u;
    if (vk == 0x10u) { p->shift_down = down; if (down) p->mouse_buttons |= 4u; else p->mouse_buttons &= ~4u; }
    if (vk == 0x11u) { p->ctrl_down = down;  if (down) p->mouse_buttons |= 8u; else p->mouse_buttons &= ~8u; }
    if (vk == 0x12u) p->alt_down = down;
    uint32_t sc = vk_to_scancode(vk);
    uint32_t lp = 1u | ((sc & 0xFFu) << 16) | ((sc & 0x100u) ? (1u << 24) : 0u);
    if (!down) lp |= 0xC0000000u;
    ww_post_msg_locked(p, p->main_hwnd, down ? 0x0100u : 0x0101u, vk, lp);
    pthread_mutex_unlock(&g_msg_lock);
}

void ww_inject_char(WWProcess* p, uint16_t ch) {
    // Torque reads text input from WM_KEYDOWN + ToUnicode (0x600e52), NOT WM_CHAR.
    // Translate printable ASCII into proper WM_KEYDOWN/WM_KEYUP (+ VK_SHIFT for uppercase).
    uint32_t vk = 0;
    bool need_shift = false;
    if (ch >= 'a' && ch <= 'z') {
        vk = (uint32_t)('A' + (ch - 'a'));
    } else if (ch >= 'A' && ch <= 'Z') {
        vk = (uint32_t)ch;
        need_shift = true;
    } else if ((ch >= '0' && ch <= '9') || ch == ' ') {
        vk = (uint32_t)ch;
    } else if (ch == '-') {
        vk = 0xBDu;
    } else if (ch == '_') {
        vk = 0xBDu; need_shift = true;
    } else if (ch == '.') {
        vk = 0xBEu;
    } else {
        ww_post_msg(p, p->main_hwnd, 0x0102u, (uint32_t)ch, 1u);
        return;
    }
    if (need_shift) ww_inject_key(p, 0x10u, true);
    ww_inject_key(p, vk, true);
    ww_inject_key(p, vk, false);
    if (need_shift) ww_inject_key(p, 0x10u, false);
}

void ww_set_camera_pad_vec(WWProcess* p, int16_t dx, int16_t dy) {
    if (!p) return;
    atomic_store(&p->cam_pad_dx, (int)dx);
    atomic_store(&p->cam_pad_dy, (int)dy);
}

void ww_request_quit(WWProcess* p) {
    atomic_store(&p->quit_requested, true);
    ww_post_msg(p, p->main_hwnd, 0x0012u, 0u, 0u);
}

// ---------------- Process Init / WWIM Sparse Image Loader / Run ----------------
static bool protect_rw(uint8_t* arena, uint32_t va, uint32_t size) {
    uint32_t p0 = va & ~4095u;
    uint32_t p1 = (va + size + 4095u) & ~4095u;
    return mprotect(arena + p0, p1 - p0, PROT_READ | PROT_WRITE) == 0;
}

bool ww_guest_protect_rw(WWProcess* p, uint32_t va, uint32_t size) {
    return protect_rw(p->cpu.mem, va, size);
}

bool ww_process_init(WWProcess* p, uint8_t* arena, const char* assets_dir,
                     const char* save_dir, void* android_asset_mgr) {
    memset(p, 0, sizeof(*p));
    p->cpu.mem = arena;
    p->cpu.fpu_cw = 0x027Fu;
    p->cpu.teb_self = WW_TEB_VA;
    p->boot_us = monotonic_us();
    p->fps_window_start_us = p->boot_us;
    if (getenv("WW_SEED")) p->seed = strtoull(getenv("WW_SEED"), NULL, 0);
    if (getenv("WWK_TRACE_IMPORTS")) p->trace_imports = true;
    if (getenv("WWK_TRACE_GL")) p->trace_gl = true;
    if (getenv("WWK_TRACE_AL")) p->trace_al = true;
    if (getenv("WWK_TRACE_VFS") || getenv("WW_TRACE_VFS")) p->trace_vfs = true;
    if (assets_dir) snprintf(p->assets_dir, sizeof(p->assets_dir), "%s", assets_dir);
    if (save_dir) snprintf(p->save_dir, sizeof(p->save_dir), "%s", save_dir);
    strcpy(p->cur_dir, "C:\\WestwardKingdoms");
    p->android_asset_mgr = android_asset_mgr;
    p->heap_next = WW_HEAP_START;
    p->main_hwnd = WW_MAIN_HWND;
    p->screen_w = WW_SCREEN_W;
    p->screen_h = WW_SCREEN_H;
    p->mouse_x = WW_SCREEN_W / 2;
    p->mouse_y = WW_SCREEN_H / 2;
    p->cursor_visible = true;
    p->btn_down_paced_frame = UINT64_MAX;
    const char* wide_env = getenv("WWK_WIDE_WIDTH");
    int wide_w = wide_env ? atoi(wide_env) : 0;
    atomic_store(&p->wide_game_w, (wide_w >= 1024 && wide_w <= 1600) ? wide_w : 0);
    wwk_hooks_reset();
    g_wwk_last_va = 0u;
    g_wwk_last_dll = NULL;
    g_wwk_last_sym = NULL;
    g_wwk_import_ring_pos = 0u;
    g_wwk_import_count = 0u;

    // Commit stack, TEB, heap arena
    if (!protect_rw(arena, WW_STACK_BASE, WW_STACK_SIZE)) return false;
    if (!protect_rw(arena, WW_TEB_VA, 0x10000u)) return false;
    if (!protect_rw(arena, WW_HEAP_START, WW_HEAP_LIMIT - WW_HEAP_START)) return false;

    // Initialize minimal Win32 TIB at WW_TEB_VA
    mem_wr32(arena, WW_TEB_VA + 0x00u, 0xFFFFFFFFu); // SEH chain end
    mem_wr32(arena, WW_TEB_VA + 0x04u, WW_STACK_TOP);
    mem_wr32(arena, WW_TEB_VA + 0x08u, WW_STACK_BASE);
    mem_wr32(arena, WW_TEB_VA + 0x18u, WW_TEB_VA);   // Self pointer
    mem_wr32(arena, WW_TEB_VA + 0x20u, 0x1000u);     // PID
    mem_wr32(arena, WW_TEB_VA + 0x24u, 0x1004u);     // TID
    p->cpu.fs0 = 0xFFFFFFFFu;
    p->cpu.esp = WW_STACK_TOP;

    if (!ww_vfs_init(p)) return false;
    wwk_hooks_reset();
    ww_gdi_init(p);
    wwk_gl_init(p);
    wwk_al_init(p);
    return true;
}

bool ww_process_load_image(WWProcess* p, const void* image_data, size_t image_size) {
    const uint8_t* b = (const uint8_t*)image_data;
    if (!b || image_size < 16) return false;
    if (memcmp(b, "WWIM", 4) == 0) {
        uint32_t base, size_of_image, num_secs;
        memcpy(&base, b + 4, 4);
        memcpy(&size_of_image, b + 8, 4);
        memcpy(&num_secs, b + 12, 4);
        (void)size_of_image;
        if (16u + num_secs * 20u > image_size) return false;
        for (uint32_t i = 0; i < num_secs; i++) {
            uint32_t rva, vsize, foff, fsize, chars;
            const uint8_t* ent = b + 16u + i * 20u;
            memcpy(&rva, ent + 0, 4);
            memcpy(&vsize, ent + 4, 4);
            memcpy(&foff, ent + 8, 4);
            memcpy(&fsize, ent + 12, 4);
            memcpy(&chars, ent + 16, 4);
            (void)chars;
            if ((size_t)foff + fsize > image_size) return false;
            uint32_t va = base + rva;
            uint32_t map_sz = vsize > fsize ? vsize : fsize;
            if (!protect_rw(p->cpu.mem, va, map_sz)) return false;
            memset(p->cpu.mem + va, 0, map_sz);
            if (fsize) memcpy(p->cpu.mem + va, b + foff, fsize);
        }
        return true;
    }
    if (!protect_rw(p->cpu.mem, WWK_EXE_IMAGE_BASE, (uint32_t)image_size)) return false;
    memcpy(p->cpu.mem + WWK_EXE_IMAGE_BASE, b, image_size);
    return true;
}

int ww_process_run(WWProcess* p) {
    p->exit_jb_valid = true;
    if (setjmp(p->exit_jb) == 0) {
        push32(&p->cpu, 0x7EFFFF00u);
        recomp_dispatch(&p->cpu, WWK_EXE_ENTRY);
    }
    p->exit_jb_valid = false;
    return p->exit_code;
}

void ww_process_shutdown(WWProcess* p) {
    for (int i = 0; i < WW_MAX_FILES; i++) {
        if (p->files[i].used && p->files[i].fp) {
            fclose(p->files[i].fp);
            p->files[i].used = false;
        }
    }
    for (int i = 0; i < WW_MAX_FINDS; i++) {
        if (p->finds[i].used) {
            for (size_t k = 0; k < p->finds[i].count; k++) free(p->finds[i].names[k]);
            free(p->finds[i].names);
            free(p->finds[i].is_dirs);
            free(p->finds[i].sizes);
            p->finds[i].used = false;
        }
    }
    wwk_al_shutdown(p);
    wwk_gl_shutdown(p);
    ww_gdi_shutdown(p);
    ww_vfs_shutdown(p);
}

// ---------------- File & Find Handle Helpers ----------------
static uint32_t alloc_file(WWProcess* p, FILE* fp, const char* path, bool writable) {
    for (int i = 1; i < WW_MAX_FILES; i++) {
        if (!p->files[i].used) {
            p->files[i].used = true;
            p->files[i].fp = fp;
            p->files[i].writable = writable;
            snprintf(p->files[i].path, sizeof(p->files[i].path), "%s", path);
            return 0x00040000u + (uint32_t)i;
        }
    }
    return 0xFFFFFFFFu;
}

WWFileHandle* get_file(WWProcess* p, uint32_t h) {
    if (h <= 0x00040000u || h >= 0x00040000u + WW_MAX_FILES) return NULL;
    WWFileHandle* fh = &p->files[h - 0x00040000u];
    return fh->used ? fh : NULL;
}

static void fill_find_data_a(CpuContext* c, uint32_t fd_va, const char* name, bool is_dir, uint32_t sz) {
    if (!wwk_guest_va_readable_ctx(c, fd_va, 320u)) return;
    memset(c->mem + fd_va, 0, 320);
    mem_wr32(c->mem, fd_va + 0u, is_dir ? 0x10u : 0x80u);
    mem_wr32(c->mem, fd_va + 32u, sz);
    write_cstr(c, fd_va + 44u, 260u, name);
}

static void fill_find_data_w(CpuContext* c, uint32_t fd_va, const char* name, bool is_dir, uint32_t sz) {
    if (!wwk_guest_va_readable_ctx(c, fd_va, 592u)) return;
    memset(c->mem + fd_va, 0, 592);
    mem_wr32(c->mem, fd_va + 0u, is_dir ? 0x10u : 0x80u);
    mem_wr32(c->mem, fd_va + 32u, sz);
    write_wstr(c, fd_va + 44u, 260u, name);
}

static void unix_time_to_filetime(time_t t, uint32_t* out_lo, uint32_t* out_hi) {
    uint64_t ft = ((uint64_t)t + 11644473600ull) * 10000000ull;
    *out_lo = (uint32_t)(ft & 0xFFFFFFFFu);
    *out_hi = (uint32_t)(ft >> 32);
}

static time_t current_unix_time(WWProcess* p) {
    if (p->headless_fast) {
        // Fixed retail build timestamp (2008-05-02 00:00:00 UTC) + deterministic seed + virtual sec
        return (time_t)(1209686400ull + p->seed + (ww_now_us(p) / 1000000ull));
    }
    return time(NULL);
}

// ---------------- Win32 Import Dispatch ----------------
bool ww_win32_call(WWProcess* p, const char* dll, const char* sym) {
    CpuContext* c = &p->cpu;
    if (!dll || !sym) return false;

    // ======== mscoree.dll (CRT exit probe) ========
    if (strcasecmp(dll, "mscoree.dll") == 0 || strcasecmp(dll, "mscoree") == 0) {
        if (!strcmp(sym, "CorExitProcess")) {
            wwk_exit_unwind(p, (int)arg_u32(c, 0));
            return true;
        }
    }

    // ======== KERNEL32.DLL & unicows.dll (Unified Canonical A/W Implementations) ========
    if (strcasecmp(dll, "KERNEL32.DLL") == 0 || strcasecmp(dll, "KERNEL32") == 0 ||
        strcasecmp(dll, "unicows.dll") == 0 || strcasecmp(dll, "unicows") == 0) {

        // Ultra-hot path: Torque invokes Enter/LeaveCriticalSection on every dMalloc/dFree
        // (millions of times per session) plus GetTickCount & TlsGetValue every tick.
        if (!strcmp(sym, "EnterCriticalSection") || !strcmp(sym, "LeaveCriticalSection")) {
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "GetTickCount")) { ret_stdcall(c, 0, ww_now_ms(p)); return true; }
        if (!strcmp(sym, "TlsGetValue")) {
            uint32_t idx = arg_u32(c, 0);
            ret_stdcall(c, 1, (idx < WW_MAX_TLS) ? p->tls_values[idx] : 0u);
            return true;
        }

        if (!strcmp(sym, "GetProcessHeap")) { ret_stdcall(c, 0, 0x00010001u); return true; }
        if (!strcmp(sym, "HeapCreate")) { ret_stdcall(c, 3, 0x00010002u); return true; }
        if (!strcmp(sym, "HeapDestroy")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "HeapAlloc")) {
            uint32_t flags = arg_u32(c, 1), bytes = arg_u32(c, 2);
            ret_stdcall(c, 3, ww_heap_alloc(p, bytes, (flags & 8u) != 0));
            return true;
        }
        if (!strcmp(sym, "HeapReAlloc")) {
            uint32_t flags = arg_u32(c, 1), ptr = arg_u32(c, 2), bytes = arg_u32(c, 3);
            if (flags & 0x10u) { // HEAP_REALLOC_IN_PLACE_ONLY
                uint32_t hdr_va = ptr - 16u;
                if (ptr >= WW_HEAP_START + 16u && ptr < WW_HEAP_LIMIT &&
                    mem_rd32(c->mem, hdr_va + 8u) == 0x57574850u) {
                    uint32_t old_sz = mem_rd32(c->mem, hdr_va + 4u);
                    uint32_t bsz = mem_rd32(c->mem, hdr_va + 12u);
                    if (bytes + 16u <= bsz) {
                        if ((flags & 8u) && bytes > old_sz) memset(c->mem + ptr + old_sz, 0, bytes - old_sz);
                        mem_wr32(c->mem, hdr_va + 4u, bytes);
                        ret_stdcall(c, 4, ptr);
                        return true;
                    }
                }
                ret_stdcall(c, 4, 0u);
                return true;
            }
            ret_stdcall(c, 4, ww_heap_realloc(p, ptr, bytes, (flags & 8u) != 0));
            return true;
        }
        if (!strcmp(sym, "HeapFree")) {
            ret_stdcall(c, 3, ww_heap_free(p, arg_u32(c, 2)) ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "HeapSize")) {
            ret_stdcall(c, 3, ww_heap_size(p, arg_u32(c, 2)));
            return true;
        }
        if (!strcmp(sym, "VirtualAlloc")) {
            uint32_t addr = arg_u32(c, 0), sz = arg_u32(c, 1);
            if (addr && addr >= WW_HEAP_START && addr < WW_HEAP_LIMIT) {
                ret_stdcall(c, 4, addr);
            } else {
                uint32_t aligned = (p->heap_next + 0xFFFFu) & ~0xFFFFu;
                uint32_t alloc_sz = ((sz ? sz : 4096u) + 0xFFFFu) & ~0xFFFFu;
                if (aligned + alloc_sz <= WW_HEAP_LIMIT) {
                    p->heap_next = aligned + alloc_sz;
                    memset(c->mem + aligned, 0, alloc_sz);
                    ret_stdcall(c, 4, aligned);
                } else {
                    ret_stdcall(c, 4, 0u);
                }
            }
            return true;
        }
        if (!strcmp(sym, "VirtualFree")) {
            uint32_t addr = arg_u32(c, 0), ftype = arg_u32(c, 2);
            if (ftype & 0x8000u) ww_heap_free(p, addr);
            ret_stdcall(c, 3, 1u);
            return true;
        }

        // File I/O (A & W)
        if (!strcmp(sym, "CreateFileA") || !strcmp(sym, "CreateFileW")) {
            char path[512];
            if (!strcmp(sym, "CreateFileW")) read_wstr(c, arg_u32(c, 0), path, sizeof(path));
            else read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            uint32_t access = arg_u32(c, 1), disp = arg_u32(c, 4);
            bool write = (access & 0x40000000u) != 0 || disp == 1u || disp == 2u || disp == 4u || disp == 5u;
            FILE* fp = write
                ? ww_vfs_open_write(p, path, disp == 2u || disp == 5u, false)
                : ww_vfs_open_read(p, path, NULL);
            if (!fp) {
                c->last_error = 2u; // ERROR_FILE_NOT_FOUND
                ret_stdcall(c, 7, 0xFFFFFFFFu);
                return true;
            }
            ret_stdcall(c, 7, alloc_file(p, fp, path, write));
            return true;
        }
        if (!strcmp(sym, "ReadFile")) {
            WWFileHandle* fh = get_file(p, arg_u32(c, 0));
            uint32_t buf_va = arg_u32(c, 1), nbytes = arg_u32(c, 2), out_va = arg_u32(c, 3);
            if (!fh || (nbytes && !wwk_hooks_va_readable(p, buf_va, nbytes))) { ret_stdcall(c, 5, 0u); return true; }
            size_t got = nbytes ? fread(c->mem + buf_va, 1, nbytes, fh->fp) : 0;
            if (out_va && wwk_hooks_va_readable(p, out_va, 4u)) mem_wr32(c->mem, out_va, (uint32_t)got);
            ret_stdcall(c, 5, 1u);
            return true;
        }
        if (!strcmp(sym, "WriteFile")) {
            uint32_t h = arg_u32(c, 0), buf_va = arg_u32(c, 1), nbytes = arg_u32(c, 2), out_va = arg_u32(c, 3);
            if (nbytes && !wwk_hooks_va_readable(p, buf_va, nbytes)) { ret_stdcall(c, 5, 0u); return true; }
            if (h == 0xFFFFFFF5u || h == 0xFFFFFFF4u) {
                if (nbytes) fwrite(c->mem + buf_va, 1, nbytes, stderr);
                if (out_va && wwk_hooks_va_readable(p, out_va, 4u)) mem_wr32(c->mem, out_va, nbytes);
                ret_stdcall(c, 5, 1u);
                return true;
            }
            WWFileHandle* fh = get_file(p, h);
            if (!fh) { ret_stdcall(c, 5, 0u); return true; }
            size_t put = nbytes ? fwrite(c->mem + buf_va, 1, nbytes, fh->fp) : 0;
            if (out_va && wwk_hooks_va_readable(p, out_va, 4u)) mem_wr32(c->mem, out_va, (uint32_t)put);
            ret_stdcall(c, 5, 1u);
            return true;
        }
        if (!strcmp(sym, "SetFilePointer")) {
            WWFileHandle* fh = get_file(p, arg_u32(c, 0));
            int32_t dist = (int32_t)arg_u32(c, 1);
            uint32_t hi_va = arg_u32(c, 2), method = arg_u32(c, 3);
            if (!fh) { ret_stdcall(c, 4, 0xFFFFFFFFu); return true; }
            int whence = (method == 1u) ? SEEK_CUR : (method == 2u ? SEEK_END : SEEK_SET);
            if (fseek(fh->fp, (long)dist, whence) != 0) { ret_stdcall(c, 4, 0xFFFFFFFFu); return true; }
            long pos = ftell(fh->fp);
            if (hi_va) mem_wr32(c->mem, hi_va, 0u);
            ret_stdcall(c, 4, (uint32_t)pos);
            return true;
        }
        if (!strcmp(sym, "SetEndOfFile")) {
            WWFileHandle* fh = get_file(p, arg_u32(c, 0));
            if (fh && fh->fp) {
                fflush(fh->fp);
                int fd = fileno(fh->fp);
                if (fd >= 0) {
                    long pos = ftell(fh->fp);
                    if (pos >= 0) (void)ftruncate(fd, (off_t)pos);
                }
            }
            ret_stdcall(c, 1, fh ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "FlushFileBuffers")) {
            WWFileHandle* fh = get_file(p, arg_u32(c, 0));
            if (fh && fh->fp) fflush(fh->fp);
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "CloseHandle")) {
            uint32_t h = arg_u32(c, 0);
            WWFileHandle* fh = get_file(p, h);
            if (fh) {
                if (fh->fp) fclose(fh->fp);
                fh->fp = NULL;
                fh->used = false;
            } else if (h > 0x00060000u && h < 0x00060000u + WW_MAX_EVENTS) {
                p->events[h - 0x00060000u].used = false;
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "GetFileType")) {
            uint32_t h = arg_u32(c, 0);
            if (h == 0xFFFFFFF6u || h == 0xFFFFFFF5u || h == 0xFFFFFFF4u) ret_stdcall(c, 1, 2u);
            else ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "GetFileAttributesA") || !strcmp(sym, "GetFileAttributesW")) {
            char path[512];
            if (!strcmp(sym, "GetFileAttributesW")) read_wstr(c, arg_u32(c, 0), path, sizeof(path));
            else read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            bool is_dir = false;
            if (!path[0] || !ww_vfs_exists(p, path, &is_dir)) {
                c->last_error = 2u;
                ret_stdcall(c, 1, 0xFFFFFFFFu);
            } else {
                ret_stdcall(c, 1, is_dir ? 0x10u : 0x80u);
            }
            return true;
        }
        if (!strcmp(sym, "SetFileAttributesA") || !strcmp(sym, "SetFileAttributesW")) {
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "CreateDirectoryA") || !strcmp(sym, "CreateDirectoryW")) {
            char path[512];
            if (!strcmp(sym, "CreateDirectoryW")) read_wstr(c, arg_u32(c, 0), path, sizeof(path));
            else read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            ret_stdcall(c, 2, ww_vfs_mkdir(p, path) ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "RemoveDirectoryA") || !strcmp(sym, "RemoveDirectoryW") ||
            !strcmp(sym, "DeleteFileA") || !strcmp(sym, "DeleteFileW")) {
            char path[512];
            if (sym[strlen(sym) - 1] == 'W') read_wstr(c, arg_u32(c, 0), path, sizeof(path));
            else read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            ret_stdcall(c, 1, ww_vfs_delete(p, path) ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "MoveFileA") || !strcmp(sym, "MoveFileW")) {
            char s1[512], s2[512];
            if (sym[strlen(sym) - 1] == 'W') {
                read_wstr(c, arg_u32(c, 0), s1, sizeof(s1));
                read_wstr(c, arg_u32(c, 1), s2, sizeof(s2));
            } else {
                read_cstr(c, arg_u32(c, 0), s1, sizeof(s1));
                read_cstr(c, arg_u32(c, 1), s2, sizeof(s2));
            }
            ret_stdcall(c, 2, ww_vfs_move(p, s1, s2) ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "CopyFileA") || !strcmp(sym, "CopyFileW")) {
            char s1[512], s2[512];
            if (sym[strlen(sym) - 1] == 'W') {
                read_wstr(c, arg_u32(c, 0), s1, sizeof(s1));
                read_wstr(c, arg_u32(c, 1), s2, sizeof(s2));
            } else {
                read_cstr(c, arg_u32(c, 0), s1, sizeof(s1));
                read_cstr(c, arg_u32(c, 1), s2, sizeof(s2));
            }
            ret_stdcall(c, 3, ww_vfs_copy(p, s1, s2) ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "FindFirstFileA") || !strcmp(sym, "FindFirstFileW")) {
            bool wide = !strcmp(sym, "FindFirstFileW");
            char full[512];
            if (wide) read_wstr(c, arg_u32(c, 0), full, sizeof(full));
            else read_cstr(c, arg_u32(c, 0), full, sizeof(full));
            uint32_t fd_va = arg_u32(c, 1);
            char dir[512], pat[256];
            char* sep = strrchr(full, '\\');
            char* sep2 = strrchr(full, '/');
            if (sep2 && (!sep || sep2 > sep)) sep = sep2;
            if (sep) {
                size_t dl = (size_t)(sep - full);
                if (dl >= sizeof(dir)) dl = sizeof(dir) - 1;
                memcpy(dir, full, dl); dir[dl] = '\0';
                snprintf(pat, sizeof(pat), "%s", sep + 1);
            } else {
                dir[0] = '\0';
                snprintf(pat, sizeof(pat), "%s", full);
            }
            int slot = -1;
            for (int i = 1; i < WW_MAX_FINDS; i++) {
                if (!p->finds[i].used) { slot = i; break; }
            }
            if (slot < 0) { ret_stdcall(c, 2, 0xFFFFFFFFu); return true; }
            WWFindHandle* fh = &p->finds[slot];
            memset(fh, 0, sizeof(*fh));
            if (p->trace_vfs) {
                fprintf(stderr, "[VFS] %s('%s') -> dir='%s' pat='%s'\n", sym, full, dir, pat);
            }
            if (!ww_vfs_list_dir(p, dir, pat, fh) || fh->count == 0) {
                if (p->trace_vfs) fprintf(stderr, "[VFS]   -> NOT_FOUND\n");
                c->last_error = 2u;
                ret_stdcall(c, 2, 0xFFFFFFFFu);
                return true;
            }
            if (p->trace_vfs) fprintf(stderr, "[VFS]   -> found %zu (first='%s' dir=%d)\n", fh->count, fh->names[0], fh->is_dirs[0]);
            fh->used = true;
            fh->pos = 1;
            if (fd_va) {
                if (wide) fill_find_data_w(c, fd_va, fh->names[0], fh->is_dirs[0], fh->sizes[0]);
                else fill_find_data_a(c, fd_va, fh->names[0], fh->is_dirs[0], fh->sizes[0]);
            }
            ret_stdcall(c, 2, 0x00050000u + (uint32_t)slot);
            return true;
        }
        if (!strcmp(sym, "FindNextFileA") || !strcmp(sym, "FindNextFileW")) {
            bool wide = !strcmp(sym, "FindNextFileW");
            uint32_t h = arg_u32(c, 0), fd_va = arg_u32(c, 1);
            if (h <= 0x00050000u || h >= 0x00050000u + WW_MAX_FINDS) { ret_stdcall(c, 2, 0u); return true; }
            WWFindHandle* fh = &p->finds[h - 0x00050000u];
            if (!fh->used || fh->pos >= fh->count) {
                c->last_error = 18u; // ERROR_NO_MORE_FILES
                ret_stdcall(c, 2, 0u);
                return true;
            }
            size_t idx = fh->pos++;
            if (fd_va) {
                if (wide) fill_find_data_w(c, fd_va, fh->names[idx], fh->is_dirs[idx], fh->sizes[idx]);
                else fill_find_data_a(c, fd_va, fh->names[idx], fh->is_dirs[idx], fh->sizes[idx]);
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "FindClose")) {
            uint32_t h = arg_u32(c, 0);
            if (h > 0x00050000u && h < 0x00050000u + WW_MAX_FINDS) {
                WWFindHandle* fh = &p->finds[h - 0x00050000u];
                if (fh->used) {
                    for (size_t k = 0; k < fh->count; k++) free(fh->names[k]);
                    free(fh->names); free(fh->is_dirs); free(fh->sizes);
                    memset(fh, 0, sizeof(*fh));
                }
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "GetCurrentDirectoryA") || !strcmp(sym, "GetCurrentDirectoryW")) {
            uint32_t cap = arg_u32(c, 0), buf_va = arg_u32(c, 1);
            uint32_t len = (uint32_t)strlen(p->cur_dir);
            if (!buf_va || cap <= len) { ret_stdcall(c, 2, len + 1u); return true; }
            uint32_t wrote = !strcmp(sym, "GetCurrentDirectoryW")
                ? write_wstr(c, buf_va, cap, p->cur_dir)
                : write_cstr(c, buf_va, cap, p->cur_dir);
            ret_stdcall(c, 2, wrote);
            return true;
        }
        if (!strcmp(sym, "SetCurrentDirectoryA") || !strcmp(sym, "SetCurrentDirectoryW")) {
            char tmp[512];
            if (!strcmp(sym, "SetCurrentDirectoryW")) read_wstr(c, arg_u32(c, 0), tmp, sizeof(tmp));
            else read_cstr(c, arg_u32(c, 0), tmp, sizeof(tmp));
            bool is_dir = false;
            if (tmp[0] && ww_vfs_exists(p, tmp, &is_dir) && is_dir) {
                snprintf(p->cur_dir, sizeof(p->cur_dir), "%s", tmp);
                ret_stdcall(c, 1, 1u);
            } else {
                c->last_error = 267u; // ERROR_DIRECTORY
                ret_stdcall(c, 1, 0u);
            }
            return true;
        }

        // Timing & Clocks
        if (!strcmp(sym, "GetTickCount")) { ret_stdcall(c, 0, ww_now_ms(p)); return true; }
        if (!strcmp(sym, "QueryPerformanceFrequency")) {
            uint32_t out_va = arg_u32(c, 0);
            if (out_va) mem_wr64(c->mem, out_va, 1000000ull);
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "QueryPerformanceCounter")) {
            uint32_t out_va = arg_u32(c, 0);
            if (out_va) mem_wr64(c->mem, out_va, ww_now_us(p));
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "Sleep")) {
            uint32_t ms = arg_u32(c, 0);
            if (p->headless_fast) {
                p->headless_tick_us += (uint64_t)(ms > 0 ? ms : 1u) * 1000ull;
            } else if (ms > 0 && ms < 250) {
                bool loading_fast = !p->paused &&
                    (strcmp(p->root_gui_name, "LoadingGui") == 0 ||
                     strcmp(p->root_gui_name, "GameLoadingGui") == 0);
                if (!loading_fast) {
                    usleep(ms * 1000u);
                }
            }
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "GetSystemTimeAsFileTime")) {
            uint32_t ft_va = arg_u32(c, 0);
            uint32_t lo, hi;
            unix_time_to_filetime(current_unix_time(p), &lo, &hi);
            if (ft_va) { mem_wr32(c->mem, ft_va, lo); mem_wr32(c->mem, ft_va + 4u, hi); }
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "FileTimeToLocalFileTime")) {
            uint32_t src = arg_u32(c, 0), dst = arg_u32(c, 1);
            if (src && dst) {
                mem_wr32(c->mem, dst, mem_rd32(c->mem, src));
                mem_wr32(c->mem, dst + 4u, mem_rd32(c->mem, src + 4u));
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "FileTimeToSystemTime")) {
            uint32_t src = arg_u32(c, 0), dst = arg_u32(c, 1);
            if (dst) {
                uint64_t ft = src ? mem_rd64(c->mem, src) : 0;
                time_t t = (ft > 116444736000000000ull)
                    ? (time_t)((ft - 116444736000000000ull) / 10000000ull)
                    : current_unix_time(p);
                struct tm tm_v;
                gmtime_r(&t, &tm_v);
                mem_wr16(c->mem, dst + 0u, (uint16_t)(tm_v.tm_year + 1900));
                mem_wr16(c->mem, dst + 2u, (uint16_t)(tm_v.tm_mon + 1));
                mem_wr16(c->mem, dst + 4u, (uint16_t)tm_v.tm_wday);
                mem_wr16(c->mem, dst + 6u, (uint16_t)tm_v.tm_mday);
                mem_wr16(c->mem, dst + 8u, (uint16_t)tm_v.tm_hour);
                mem_wr16(c->mem, dst + 10u, (uint16_t)tm_v.tm_min);
                mem_wr16(c->mem, dst + 12u, (uint16_t)tm_v.tm_sec);
                mem_wr16(c->mem, dst + 14u, 0u);
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "GetTimeZoneInformation")) {
            uint32_t va = arg_u32(c, 0);
            if (wwk_hooks_va_readable(p, va, 172u)) memset(c->mem + va, 0, 172);
            ret_stdcall(c, 1, 0u);
            return true;
        }

        // Sync, Threads & Events
        if (!strcmp(sym, "InitializeCriticalSection") || !strcmp(sym, "EnterCriticalSection") ||
            !strcmp(sym, "LeaveCriticalSection") || !strcmp(sym, "DeleteCriticalSection")) {
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "InitializeCriticalSectionAndSpinCount")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "TryEnterCriticalSection")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "InterlockedIncrement")) {
            uint32_t va = arg_u32(c, 0);
            if (!wwk_hooks_va_readable(p, va, 4u)) { ret_stdcall(c, 1, 0u); return true; }
            uint32_t v = mem_rd32(c->mem, va) + 1u;
            mem_wr32(c->mem, va, v);
            ret_stdcall(c, 1, v);
            return true;
        }
        if (!strcmp(sym, "InterlockedDecrement")) {
            uint32_t va = arg_u32(c, 0);
            if (!wwk_hooks_va_readable(p, va, 4u)) { ret_stdcall(c, 1, 0u); return true; }
            uint32_t v = mem_rd32(c->mem, va) - 1u;
            mem_wr32(c->mem, va, v);
            ret_stdcall(c, 1, v);
            return true;
        }
        if (!strcmp(sym, "InterlockedExchange")) {
            uint32_t va = arg_u32(c, 0), nv = arg_u32(c, 1);
            if (!wwk_hooks_va_readable(p, va, 4u)) { ret_stdcall(c, 2, 0u); return true; }
            uint32_t ov = mem_rd32(c->mem, va);
            mem_wr32(c->mem, va, nv);
            ret_stdcall(c, 2, ov);
            return true;
        }
        if (!strcmp(sym, "CreateEventA") || !strcmp(sym, "CreateEventW")) {
            int slot = -1;
            for (int i = 1; i < WW_MAX_EVENTS; i++) {
                if (!p->events[i].used) { slot = i; break; }
            }
            if (slot < 0) { ret_stdcall(c, 4, 0u); return true; }
            p->events[slot].used = true;
            p->events[slot].manual_reset = arg_u32(c, 1) != 0;
            p->events[slot].signaled = arg_u32(c, 2) != 0;
            ret_stdcall(c, 4, 0x00060000u + (uint32_t)slot);
            return true;
        }
        if (!strcmp(sym, "SetEvent") || !strcmp(sym, "ResetEvent")) {
            uint32_t h = arg_u32(c, 0);
            if (h > 0x00060000u && h < 0x00060000u + WW_MAX_EVENTS) {
                p->events[h - 0x00060000u].signaled = !strcmp(sym, "SetEvent");
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "WaitForSingleObject")) {
            uint32_t h = arg_u32(c, 0), ms = arg_u32(c, 1);
            if (h > 0x00060000u && h < 0x00060000u + WW_MAX_EVENTS) {
                WWEventObj* ev = &p->events[h - 0x00060000u];
                if (ev->used && ev->is_semaphore) {
                    if (ev->sem_count > 0) {
                        ev->sem_count--;
                        ret_stdcall(c, 2, 0u); // WAIT_OBJECT_0
                    } else if (ms == 0u) {
                        ret_stdcall(c, 2, 0x00000102u); // WAIT_TIMEOUT
                    } else {
                        ret_stdcall(c, 2, 0u); // Avoid deadlock on single thread
                    }
                    return true;
                }
            }
            ret_stdcall(c, 2, 0u); // WAIT_OBJECT_0
            return true;
        }
        if (!strcmp(sym, "CreateThread")) {
            uint32_t start_va = arg_u32(c, 2);
            uint32_t param = arg_u32(c, 3);
            uint32_t tid_va = arg_u32(c, 5);
            if (tid_va) mem_wr32(c->mem, tid_va, 0x1008u);
            fprintf(stderr, "[WWK] CreateThread running synchronously start=0x%08x arg=0x%08x\n", start_va, param);
            // Pop CreateThread's 6 args first, then execute finite worker thread synchronously
            // (preserving all caller registers & stack deterministically!).
            ret_stdcall(c, 6, 0x00080001u);
            if (start_va) {
                uint32_t seax = c->eax, secx = c->ecx, sedx = c->edx;
                uint32_t sebx = c->ebx, sesi = c->esi, sedi = c->edi, sebp = c->ebp, sesp = c->esp;
                bool prev_worker_valid = p->worker_jb_valid;
                jmp_buf prev_worker_jb;
                if (prev_worker_valid) memcpy(&prev_worker_jb, &p->worker_jb, sizeof(jmp_buf));
                p->worker_jb_valid = true;
                if (setjmp(p->worker_jb) == 0) {
                    push32(c, param);
                    push32(c, 0x7EFFFF04u);
                    recomp_dispatch(c, start_va);
                }
                p->worker_jb_valid = prev_worker_valid;
                if (prev_worker_valid) memcpy(&p->worker_jb, &prev_worker_jb, sizeof(jmp_buf));
                c->eax = seax; c->ecx = secx; c->edx = sedx;
                c->ebx = sebx; c->esi = sesi; c->edi = sedi; c->ebp = sebp; c->esp = sesp;
            }
            return true;
        }
        if (!strcmp(sym, "ResumeThread")) { ret_stdcall(c, 1, 1u); return true; }
        // Gate 1: All noreturn APIs unwind cleanly via longjmp — NEVER return into int3!
        if (!strcmp(sym, "ExitThread")) {
            if (p->worker_jb_valid) {
                longjmp(p->worker_jb, 1);
            }
            wwk_exit_unwind(p, (int)arg_u32(c, 0));
            return true;
        }
        if (!strcmp(sym, "ExitProcess") || !strcmp(sym, "FatalExit")) {
            int code = (int)arg_u32(c, 0);
            if ((code != 0 || !strcmp(sym, "FatalExit")) && p->last_error[0] == '\0') {
                uint32_t ret0 = (c->esp >= WW_STACK_BASE && c->esp < WW_STACK_TOP) ? mem_rd32(c->mem, c->esp) : 0u;
                snprintf(p->last_error, sizeof(p->last_error),
                         "Abnormal %s(code=0x%x) at ret=0x%08x last_fn=0x%08x frame=%llu gui=%s/%s",
                         sym, (unsigned)code, ret0, g_wwk_last_va,
                         (unsigned long long)p->frame_count, p->root_gui_name, p->top_gui_name);
                if (p->on_error) p->on_error(p->cb_user, p->last_error);
            }
            wwk_exit_unwind(p, code);
            return true;
        }
        if (!strcmp(sym, "TerminateProcess")) {
            int code = (int)arg_u32(c, 1);
            if (p->last_error[0] == '\0') {
                uint32_t ret0 = (c->esp >= WW_STACK_BASE && c->esp < WW_STACK_TOP) ? mem_rd32(c->mem, c->esp) : 0u;
                snprintf(p->last_error, sizeof(p->last_error),
                         "Guest TerminateProcess(code=0x%x) at ret=0x%08x last_fn=0x%08x frame=%llu gui=%s/%s",
                         (unsigned)code, ret0, g_wwk_last_va,
                         (unsigned long long)p->frame_count, p->root_gui_name, p->top_gui_name);
                if (p->on_error) p->on_error(p->cb_user, p->last_error);
            }
            wwk_exit_unwind(p, code);
            return true;
        }
        if (!strcmp(sym, "GetExitCodeProcess")) {
            uint32_t out_va = arg_u32(c, 1);
            if (out_va) mem_wr32(c->mem, out_va, 0u);
            ret_stdcall(c, 2, 1u);
            return true;
        }

        // TLS & FLS (backed by real slots so MSVC CRT _ptd persists across calls!)
        if (!strcmp(sym, "TlsAlloc")) {
            uint32_t idx = 0xFFFFFFFFu;
            for (uint32_t i = 0; i < WW_MAX_TLS; i++) {
                if (!p->tls_used[i]) { p->tls_used[i] = true; p->tls_values[i] = 0; idx = i; break; }
            }
            ret_stdcall(c, 0, idx);
            return true;
        }
        if (!strcmp(sym, "FlsAlloc")) {
            uint32_t idx = 0xFFFFFFFFu;
            for (uint32_t i = 0; i < WW_MAX_TLS; i++) {
                if (!p->tls_used[i]) { p->tls_used[i] = true; p->tls_values[i] = 0; idx = i; break; }
            }
            ret_stdcall(c, 1, idx);
            return true;
        }
        if (!strcmp(sym, "TlsFree") || !strcmp(sym, "FlsFree")) {
            uint32_t idx = arg_u32(c, 0);
            if (idx < WW_MAX_TLS) { p->tls_used[idx] = false; p->tls_values[idx] = 0; }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "TlsGetValue") || !strcmp(sym, "FlsGetValue")) {
            uint32_t idx = arg_u32(c, 0);
            c->last_error = 0u;
            ret_stdcall(c, 1, idx < WW_MAX_TLS ? p->tls_values[idx] : 0u);
            return true;
        }
        if (!strcmp(sym, "TlsSetValue") || !strcmp(sym, "FlsSetValue")) {
            uint32_t idx = arg_u32(c, 0);
            if (idx < WW_MAX_TLS) p->tls_values[idx] = arg_u32(c, 1);
            ret_stdcall(c, 2, 1u);
            return true;
        }

        // Process / CRT / Locale / Codepage
        if (!strcmp(sym, "EncodePointer") || !strcmp(sym, "DecodePointer")) {
            ret_stdcall(c, 1, arg_u32(c, 0));
            return true;
        }
        if (!strcmp(sym, "IsProcessorFeaturePresent")) {
            uint32_t feat = arg_u32(c, 0);
            // Report MMX(3), SSE(6), SSE2(10), RDTSC(8)
            uint32_t has = (feat == 3u || feat == 6u || feat == 8u || feat == 10u) ? 1u : 0u;
            ret_stdcall(c, 1, has);
            return true;
        }
        if (!strcmp(sym, "GetLastError")) { ret_stdcall(c, 0, c->last_error); return true; }
        if (!strcmp(sym, "SetLastError")) { c->last_error = arg_u32(c, 0); ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "GetCurrentProcessId")) { ret_stdcall(c, 0, 0x1000u); return true; }
        if (!strcmp(sym, "GetCurrentThreadId")) { ret_stdcall(c, 0, 0x1004u); return true; }
        if (!strcmp(sym, "GetCurrentProcess")) { ret_stdcall(c, 0, 0xFFFFFFFFu); return true; }
        if (!strcmp(sym, "GetCurrentThread")) { ret_stdcall(c, 0, 0xFFFFFFFEu); return true; }
        if (!strcmp(sym, "IsDebuggerPresent")) { ret_stdcall(c, 0, 0u); return true; }
        if (!strcmp(sym, "SetUnhandledExceptionFilter")) { ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "UnhandledExceptionFilter")) { ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "OutputDebugStringA") || !strcmp(sym, "OutputDebugStringW")) {
            char msg[256];
            if (!strcmp(sym, "OutputDebugStringW")) read_wstr(c, arg_u32(c, 0), msg, sizeof(msg));
            else read_cstr(c, arg_u32(c, 0), msg, sizeof(msg));
            W32_LOG("Debug: %s", msg);
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "GetModuleHandleA") || !strcmp(sym, "GetModuleHandleW")) {
            uint32_t nm_va = arg_u32(c, 0);
            if (!nm_va) { ret_stdcall(c, 1, WWK_EXE_IMAGE_BASE); return true; }
            char nm[128];
            if (!strcmp(sym, "GetModuleHandleW")) read_wstr(c, nm_va, nm, sizeof(nm));
            else read_cstr(c, nm_va, nm, sizeof(nm));
            ret_stdcall(c, 1, ww_module_load(p, nm));
            return true;
        }
        if (!strcmp(sym, "LoadLibraryA") || !strcmp(sym, "LoadLibraryW")) {
            char nm[128];
            if (!strcmp(sym, "LoadLibraryW")) read_wstr(c, arg_u32(c, 0), nm, sizeof(nm));
            else read_cstr(c, arg_u32(c, 0), nm, sizeof(nm));
            // Legacy 3dfx Voodoo Glide / unavailable hardware driver probes must return NULL
            if (!strncasecmp(nm, "glide", 5) || !strncasecmp(nm, "3dfx", 4) ||
                !strcasecmp(nm, "slgwcsvs.dll") || !strcasecmp(nm, "slgwcsvs")) {
                c->last_error = 126u; // ERROR_MOD_NOT_FOUND
                ret_stdcall(c, 1, 0u);
                return true;
            }
            ret_stdcall(c, 1, ww_module_load(p, nm));
            return true;
        }
        if (!strcmp(sym, "GetProcAddress")) {
            uint32_t hmod = arg_u32(c, 0), nm_va = arg_u32(c, 1);
            char nm[128];
            if (nm_va < 0x10000u) snprintf(nm, sizeof(nm), "#%u", nm_va);
            else read_cstr(c, nm_va, nm, sizeof(nm));
            const char* dname = ww_module_name(p, hmod);
            uint32_t thunk = ww_register_thunk(p, dname, nm);
            if (thunk == 0) {
                fprintf(stderr, "[WWK] GetProcAddress(%s, %s) -> NULL (thunks=%u/%u)\n",
                        dname, nm, p->thunk_count, (unsigned)WW_MAX_THUNKS);
            }
            ret_stdcall(c, 2, thunk);
            return true;
        }
        if (!strcmp(sym, "GetModuleFileNameA") || !strcmp(sym, "GetModuleFileNameW")) {
            uint32_t buf_va = arg_u32(c, 1), cap = arg_u32(c, 2);
            const char* exe_path = "C:\\WestwardKingdoms\\Westward_Kingdoms.exe";
            uint32_t n = !strcmp(sym, "GetModuleFileNameW")
                ? write_wstr(c, buf_va, cap, exe_path)
                : write_cstr(c, buf_va, cap, exe_path);
            ret_stdcall(c, 3, n);
            return true;
        }
        if (!strcmp(sym, "GetCommandLineA")) {
            uint32_t va = WW_TEB_VA + 0x100u;
            write_cstr(c, va, 128u, "\"C:\\WestwardKingdoms\\Westward_Kingdoms.exe\"");
            ret_stdcall(c, 0, va);
            return true;
        }
        if (!strcmp(sym, "GetCommandLineW")) {
            uint32_t va = WW_TEB_VA + 0x300u;
            write_wstr(c, va, 128u, "\"C:\\WestwardKingdoms\\Westward_Kingdoms.exe\"");
            ret_stdcall(c, 0, va);
            return true;
        }
        if (!strcmp(sym, "GetStartupInfoA") || !strcmp(sym, "GetStartupInfoW")) {
            uint32_t va = arg_u32(c, 0);
            if (va) { memset(c->mem + va, 0, 68); mem_wr32(c->mem, va, 68u); }
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "GetVersionExA") || !strcmp(sym, "GetVersionExW")) {
            uint32_t va = arg_u32(c, 0);
            if (va) {
                mem_wr32(c->mem, va + 4u, 5u); // Windows XP 5.1
                mem_wr32(c->mem, va + 8u, 1u);
                mem_wr32(c->mem, va + 12u, 2600u);
                mem_wr32(c->mem, va + 16u, 2u); // VER_PLATFORM_WIN32_NT
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "GetEnvironmentStrings") || !strcmp(sym, "GetEnvironmentStringsA")) {
            uint32_t va = WW_TEB_VA + 0x200u;
            mem_wr16(c->mem, va, 0u);
            ret_stdcall(c, 0, va);
            return true;
        }
        if (!strcmp(sym, "GetEnvironmentStringsW")) {
            uint32_t va = WW_TEB_VA + 0x220u;
            mem_wr32(c->mem, va, 0u);
            ret_stdcall(c, 0, va);
            return true;
        }
        if (!strcmp(sym, "FreeEnvironmentStringsA") || !strcmp(sym, "FreeEnvironmentStringsW")) {
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "GetEnvironmentVariableA") || !strcmp(sym, "GetEnvironmentVariableW")) {
            ret_stdcall(c, 3, 0u);
            return true;
        }
        if (!strcmp(sym, "SetEnvironmentVariableA") || !strcmp(sym, "SetEnvironmentVariableW")) {
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "SetHandleCount")) { ret_stdcall(c, 1, arg_u32(c, 0)); return true; }
        if (!strcmp(sym, "GetStdHandle")) { ret_stdcall(c, 1, arg_u32(c, 0)); return true; }
        if (!strcmp(sym, "SetStdHandle")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "GetConsoleCP") || !strcmp(sym, "GetConsoleOutputCP") ||
            !strcmp(sym, "GetACP") || !strcmp(sym, "GetOEMCP")) {
            ret_stdcall(c, 0, 1252u);
            return true;
        }
        if (!strcmp(sym, "GetConsoleMode")) { ret_stdcall(c, 2, 0u); return true; }
        if (!strcmp(sym, "WriteConsoleA") || !strcmp(sym, "WriteConsoleW")) {
            uint32_t n = arg_u32(c, 2), out_va = arg_u32(c, 3);
            if (out_va) mem_wr32(c->mem, out_va, n);
            ret_stdcall(c, 5, 1u);
            return true;
        }
        if (!strcmp(sym, "IsValidCodePage")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "GetCPInfo")) {
            uint32_t va = arg_u32(c, 1);
            if (va) { memset(c->mem + va, 0, 20); mem_wr32(c->mem, va, 1u); mem_wr8(c->mem, va + 4u, '?'); }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "IsDBCSLeadByte")) { ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "IsDBCSLeadByteEx")) { ret_stdcall(c, 2, 0u); return true; }
        if (!strcmp(sym, "MultiByteToWideChar")) {
            uint32_t src_va = arg_u32(c, 2);
            int32_t src_len = (int32_t)arg_u32(c, 3);
            uint32_t dst_va = arg_u32(c, 4);
            int32_t dst_cap = (int32_t)arg_u32(c, 5);
            if (src_len < 0) {
                src_len = 0;
                while (mem_rd8(c->mem, src_va + (uint32_t)src_len)) src_len++;
                src_len++;
            }
            if (dst_cap == 0 || !dst_va) { ret_stdcall(c, 6, (uint32_t)src_len); return true; }
            int32_t n = src_len < dst_cap ? src_len : dst_cap;
            for (int32_t i = 0; i < n; i++) mem_wr16(c->mem, dst_va + (uint32_t)i * 2u, mem_rd8(c->mem, src_va + (uint32_t)i));
            ret_stdcall(c, 6, (uint32_t)n);
            return true;
        }
        if (!strcmp(sym, "WideCharToMultiByte")) {
            uint32_t src_va = arg_u32(c, 2);
            int32_t src_len = (int32_t)arg_u32(c, 3);
            uint32_t dst_va = arg_u32(c, 4);
            int32_t dst_cap = (int32_t)arg_u32(c, 5);
            uint32_t used_def = arg_u32(c, 7);
            if (used_def) mem_wr32(c->mem, used_def, 0u);
            if (src_len < 0) {
                src_len = 0;
                while (mem_rd16(c->mem, src_va + (uint32_t)src_len * 2u)) src_len++;
                src_len++;
            }
            if (dst_cap == 0 || !dst_va) { ret_stdcall(c, 8, (uint32_t)src_len); return true; }
            int32_t n = src_len < dst_cap ? src_len : dst_cap;
            for (int32_t i = 0; i < n; i++) {
                uint16_t w = mem_rd16(c->mem, src_va + (uint32_t)i * 2u);
                mem_wr8(c->mem, dst_va + (uint32_t)i, w < 256 ? (uint8_t)w : (uint8_t)'?');
            }
            ret_stdcall(c, 8, (uint32_t)n);
            return true;
        }
        if (!strcmp(sym, "GetStringTypeW") || !strcmp(sym, "GetStringTypeA") ||
            !strcmp(sym, "GetStringTypeExA") || !strcmp(sym, "GetStringTypeExW")) {
            bool is_w4 = !strcmp(sym, "GetStringTypeW");
            bool wide = is_w4 || !strcmp(sym, "GetStringTypeExW");
            uint32_t src_va = arg_u32(c, is_w4 ? 1u : 2u);
            int32_t len = (int32_t)arg_u32(c, is_w4 ? 2u : 3u);
            uint32_t out_va = arg_u32(c, is_w4 ? 3u : 4u);
            if (len < 0) {
                len = 0;
                while (wide ? mem_rd16(c->mem, src_va + (uint32_t)len * 2u) : mem_rd8(c->mem, src_va + (uint32_t)len)) len++;
                len++;
            }
            for (int32_t i = 0; i < len; i++) {
                int ch = wide ? (int)mem_rd16(c->mem, src_va + (uint32_t)i * 2u) : (int)mem_rd8(c->mem, src_va + (uint32_t)i);
                uint16_t f = 0;
                if (ch < 128) {
                    if (isupper(ch)) f |= 0x0001u | 0x0100u;
                    if (islower(ch)) f |= 0x0002u | 0x0100u;
                    if (isdigit(ch)) f |= 0x0004u;
                    if (isspace(ch)) f |= 0x0008u;
                    if (ispunct(ch)) f |= 0x0010u;
                    if (iscntrl(ch)) f |= 0x0020u;
                    if (ch == ' ' || ch == '\t') f |= 0x0040u;
                    if (isxdigit(ch)) f |= 0x0080u;
                }
                mem_wr16(c->mem, out_va + (uint32_t)i * 2u, f);
            }
            ret_stdcall(c, is_w4 ? 4u : 5u, 1u);
            return true;
        }
        if (!strcmp(sym, "LCMapStringA") || !strcmp(sym, "LCMapStringW") || !strcmp(sym, "LCMapStringEx")) {
            bool is_ex = !strcmp(sym, "LCMapStringEx");
            bool wide = is_ex || !strcmp(sym, "LCMapStringW");
            uint32_t flags = arg_u32(c, 1), src_va = arg_u32(c, 2);
            int32_t slen = (int32_t)arg_u32(c, 3);
            uint32_t dst_va = arg_u32(c, 4);
            int32_t dcap = (int32_t)arg_u32(c, 5);
            if (slen < 0) {
                slen = 0;
                while (wide ? mem_rd16(c->mem, src_va + (uint32_t)slen * 2u) : mem_rd8(c->mem, src_va + (uint32_t)slen)) slen++;
                slen++;
            }
            if (dcap == 0 || !dst_va) { ret_stdcall(c, is_ex ? 9u : 6u, (uint32_t)slen); return true; }
            int32_t n = slen < dcap ? slen : dcap;
            for (int32_t i = 0; i < n; i++) {
                int ch = wide ? (int)mem_rd16(c->mem, src_va + (uint32_t)i * 2u) : (int)mem_rd8(c->mem, src_va + (uint32_t)i);
                if (ch < 128) {
                    if (flags & 0x0100u) ch = tolower(ch);
                    if (flags & 0x0200u) ch = toupper(ch);
                }
                if (wide) mem_wr16(c->mem, dst_va + (uint32_t)i * 2u, (uint16_t)ch);
                else mem_wr8(c->mem, dst_va + (uint32_t)i, (uint8_t)ch);
            }
            ret_stdcall(c, is_ex ? 9u : 6u, (uint32_t)n);
            return true;
        }
        if (!strcmp(sym, "CompareStringA") || !strcmp(sym, "CompareStringW")) {
            bool wide = !strcmp(sym, "CompareStringW");
            bool nocase = (arg_u32(c, 1) & 1u) != 0;
            uint32_t s1 = arg_u32(c, 2), s2 = arg_u32(c, 4);
            int32_t l1 = (int32_t)arg_u32(c, 3), l2 = (int32_t)arg_u32(c, 5);
            int32_t i = 0, cmp = 0;
            while (true) {
                bool e1 = (l1 >= 0) ? (i >= l1) : ((wide ? mem_rd16(c->mem, s1 + (uint32_t)i * 2u) : mem_rd8(c->mem, s1 + (uint32_t)i)) == 0);
                bool e2 = (l2 >= 0) ? (i >= l2) : ((wide ? mem_rd16(c->mem, s2 + (uint32_t)i * 2u) : mem_rd8(c->mem, s2 + (uint32_t)i)) == 0);
                if (e1 && e2) break;
                if (e1) { cmp = -1; break; }
                if (e2) { cmp = 1; break; }
                int c1 = wide ? mem_rd16(c->mem, s1 + (uint32_t)i * 2u) : mem_rd8(c->mem, s1 + (uint32_t)i);
                int c2 = wide ? mem_rd16(c->mem, s2 + (uint32_t)i * 2u) : mem_rd8(c->mem, s2 + (uint32_t)i);
                if (nocase && c1 < 128 && c2 < 128) { c1 = tolower(c1); c2 = tolower(c2); }
                if (c1 != c2) { cmp = c1 < c2 ? -1 : 1; break; }
                i++;
            }
            ret_stdcall(c, 6, cmp < 0 ? 1u : (cmp > 0 ? 3u : 2u));
            return true;
        }
        if (!strcmp(sym, "lstrcmpW") || !strcmp(sym, "lstrcmpiW") ||
            !strcmp(sym, "lstrcmpA") || !strcmp(sym, "lstrcmpiA")) {
            bool wide = sym[strlen(sym) - 1] == 'W';
            bool nocase = (sym[6] == 'i');
            uint32_t s1 = arg_u32(c, 0), s2 = arg_u32(c, 1);
            int32_t i = 0, cmp = 0;
            while (true) {
                int c1 = wide ? mem_rd16(c->mem, s1 + (uint32_t)i * 2u) : mem_rd8(c->mem, s1 + (uint32_t)i);
                int c2 = wide ? mem_rd16(c->mem, s2 + (uint32_t)i * 2u) : mem_rd8(c->mem, s2 + (uint32_t)i);
                if (nocase && c1 < 128 && c2 < 128) { c1 = tolower(c1); c2 = tolower(c2); }
                if (c1 != c2) { cmp = c1 < c2 ? -1 : 1; break; }
                if (c1 == 0) break;
                i++;
            }
            ret_stdcall(c, 2, (uint32_t)cmp);
            return true;
        }
        if (!strcmp(sym, "GetLocaleInfoA") || !strcmp(sym, "GetLocaleInfoW")) {
            bool wide = !strcmp(sym, "GetLocaleInfoW");
            uint32_t dst_va = arg_u32(c, 2), cap = arg_u32(c, 3);
            const char* val = "1252";
            if (cap == 0 || !dst_va) ret_stdcall(c, 4, (uint32_t)(strlen(val) + 1));
            else ret_stdcall(c, 4, (wide ? write_wstr(c, dst_va, cap, val) : write_cstr(c, dst_va, cap, val)) + 1u);
            return true;
        }
        if (!strcmp(sym, "RaiseException")) {
            uint32_t code = arg_u32(c, 0);
            uint32_t nargs = arg_u32(c, 2);
            uint32_t args_va = arg_u32(c, 3);
            uint32_t caller_va = wwk_hooks_va_readable(p, c->esp, 4u) ? mem_rd32(c->mem, c->esp) : 0u;
            char cxx_name[96] = "";
            if (code == 0xE06D7363u && nargs >= 3u && wwk_hooks_va_readable(p, args_va, 12u)) {
                uint32_t ti = mem_rd32(c->mem, args_va + 8u);
                if (wwk_hooks_va_readable(p, ti, 16u)) {
                    uint32_t cta = mem_rd32(c->mem, ti + 12u);
                    if (wwk_hooks_va_readable(p, cta, 8u)) {
                        uint32_t ct = mem_rd32(c->mem, cta + 4u);
                        if (wwk_hooks_va_readable(p, ct, 8u)) {
                            uint32_t td = mem_rd32(c->mem, ct + 4u);
                            if (wwk_hooks_va_readable(p, td + 8u, 4u)) {
                                read_cstr(c, td + 8u, cxx_name, sizeof(cxx_name));
                            }
                        }
                    }
                }
            }
            char msg[192];
            if (cxx_name[0]) {
                snprintf(msg, sizeof(msg), "Guest C++ exception %s (code=0x%08x caller=0x%08x)",
                         cxx_name, code, caller_va);
            } else {
                snprintf(msg, sizeof(msg), "Guest RaiseException(code=0x%08x caller=0x%08x)",
                         code, caller_va);
            }
            recomp_unimplemented(c, caller_va, msg);
            return true;
        }
        if (!strcmp(sym, "RtlUnwind")) { ret_stdcall(c, 4, 0u); return true; }
        if (!strcmp(sym, "LockResource")) { ret_stdcall(c, 1, arg_u32(c, 0)); return true; }
        if (!strcmp(sym, "FindResourceA") || !strcmp(sym, "FindResourceW")) { ret_stdcall(c, 3, 0u); return true; }
        if (!strcmp(sym, "LoadResource")) { ret_stdcall(c, 2, 0u); return true; }
        if (!strcmp(sym, "SizeofResource")) { ret_stdcall(c, 2, 0u); return true; }
        if (!strcmp(sym, "lstrlen") || !strcmp(sym, "lstrlenA")) {
            uint32_t s = arg_u32(c, 0);
            uint32_t n = 0u;
            if (s && wwk_hooks_va_readable(p, s, 1u)) {
                while (mem_rd8(c->mem, s + n) != 0u && n < 65536u) n++;
            }
            ret_stdcall(c, 1, n);
            return true;
        }
        if (!strcmp(sym, "lstrlenW")) {
            uint32_t s = arg_u32(c, 0);
            uint32_t n = 0u;
            if (s && wwk_hooks_va_readable(p, s, 2u)) {
                while (mem_rd16(c->mem, s + n * 2u) != 0u && n < 65536u) n++;
            }
            ret_stdcall(c, 1, n);
            return true;
        }
    }

    // ======== USER32.dll & unicows.dll ========
    if (strcasecmp(dll, "USER32.dll") == 0 || strcasecmp(dll, "USER32") == 0 ||
        strcasecmp(dll, "unicows.dll") == 0 || strcasecmp(dll, "unicows") == 0) {
        if (!strcmp(sym, "RegisterClassA") || !strcmp(sym, "RegisterClassW") ||
            !strcmp(sym, "RegisterClassExA") || !strcmp(sym, "RegisterClassExW")) {
            uint32_t wc_va = arg_u32(c, 0);
            if (wc_va) {
                bool is_ex = (strstr(sym, "Ex") != NULL);
                uint32_t wp = mem_rd32(c->mem, wc_va + (is_ex ? 8u : 4u));
                // Never let a Curtain/dummy class using DefWindowProc thunk overwrite the real guest WndProc!
                if (wp && wp < WW_THUNK_BASE) {
                    p->wndproc_va = wp;
                }
            }
            ret_stdcall(c, 1, 0xC001u);
            return true;
        }
        if (!strcmp(sym, "UnregisterClassA") || !strcmp(sym, "UnregisterClassW")) {
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "CreateWindowExA") || !strcmp(sym, "CreateWindowExW")) {
            uint32_t ex_style = arg_u32(c, 0);
            uint32_t style = arg_u32(c, 3);
            uint32_t lpparam = arg_u32(c, 11);
            p->wnd_ex_style = ex_style;
            p->wnd_style = style;
            p->main_hwnd = WW_MAIN_HWND;
            if (p->wndproc_va) {
                uint32_t cs_va = WW_TEB_VA + 0x500u;
                memset(c->mem + cs_va, 0, 48);
                mem_wr32(c->mem, cs_va + 0u, lpparam);
                ww_call_guest_stdcall4(p, p->wndproc_va, p->main_hwnd, 0x0001u, 0u, cs_va);
                ww_call_guest_stdcall4(p, p->wndproc_va, p->main_hwnd, 0x0006u, 1u, 0u); // WM_ACTIVATE(WA_ACTIVE)
                ww_call_guest_stdcall4(p, p->wndproc_va, p->main_hwnd, 0x0007u, 0u, 0u); // WM_SETFOCUS
            }
            ret_stdcall(c, 12, p->main_hwnd);
            return true;
        }
        if (!strcmp(sym, "DestroyWindow")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "DefWindowProcA") || !strcmp(sym, "DefWindowProcW")) { ret_stdcall(c, 4, 0u); return true; }
        if (!strcmp(sym, "FindWindowA") || !strcmp(sym, "FindWindowW")) { ret_stdcall(c, 2, 0u); return true; }
        if (!strcmp(sym, "GetActiveWindow")) { ret_stdcall(c, 0, p->main_hwnd); return true; }
        if (!strcmp(sym, "GetLastActivePopup")) { ret_stdcall(c, 1, p->main_hwnd); return true; }
        if (!strcmp(sym, "GetProcessWindowStation")) { ret_stdcall(c, 0, 0x00090001u); return true; }
        if (!strcmp(sym, "GetUserObjectInformationA") || !strcmp(sym, "GetUserObjectInformationW")) {
            uint32_t idx = arg_u32(c, 1), buf_va = arg_u32(c, 2), cap = arg_u32(c, 3), out_len = arg_u32(c, 4);
            if (idx == 1u && buf_va && cap >= 12u) { // UOI_FLAGS
                mem_wr32(c->mem, buf_va + 0u, 0u);
                mem_wr32(c->mem, buf_va + 4u, 0u);
                mem_wr32(c->mem, buf_va + 8u, 1u); // WSF_VISIBLE
            }
            if (out_len) mem_wr32(c->mem, out_len, 12u);
            ret_stdcall(c, 5, 1u);
            return true;
        }
        if (!strcmp(sym, "GetSystemMetrics")) {
            uint32_t idx = arg_u32(c, 0);
            uint32_t val = 0;
            if (idx == 0u) val = (uint32_t)(p->screen_w > 0 ? p->screen_w : WW_SCREEN_W);
            else if (idx == 1u) val = (uint32_t)(p->screen_h > 0 ? p->screen_h : WW_SCREEN_H);
            ret_stdcall(c, 1, val);
            return true;
        }
        if (!strcmp(sym, "GetWindowRect") || !strcmp(sym, "GetClientRect")) {
            uint32_t rc_va = arg_u32(c, 1);
            if (rc_va) {
                mem_wr32(c->mem, rc_va + 0u, 0u);
                mem_wr32(c->mem, rc_va + 4u, 0u);
                mem_wr32(c->mem, rc_va + 8u, (uint32_t)(p->screen_w > 0 ? p->screen_w : WW_SCREEN_W));
                mem_wr32(c->mem, rc_va + 12u, (uint32_t)(p->screen_h > 0 ? p->screen_h : WW_SCREEN_H));
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "GetCursorPos")) {
            uint32_t pt_va = arg_u32(c, 0);
            if (pt_va) {
                pthread_mutex_lock(&g_msg_lock);
                int32_t sw = p->screen_w > 0 ? p->screen_w : WW_SCREEN_W;
                int32_t sh = p->screen_h > 0 ? p->screen_h : WW_SCREEN_H;
                int32_t x = p->mouse_x, y = p->mouse_y;
                if (p->touch_mode && !p->touch_down && !p->hw_mouse_active && !p->placing_building) {
                    if (x < 24) x = 24;
                    if (x > sw - 25) x = sw - 25;
                    if (y < 24) y = 24;
                    if (y > sh - 25) y = sh - 25;
                }
                pthread_mutex_unlock(&g_msg_lock);
                mem_wr32(c->mem, pt_va + 0u, (uint32_t)x);
                mem_wr32(c->mem, pt_va + 4u, (uint32_t)y);
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "ScreenToClient") || !strcmp(sym, "ClientToScreen")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "SetCapture")) {
            uint32_t prev = p->capture_hwnd;
            p->capture_hwnd = arg_u32(c, 0);
            ret_stdcall(c, 1, prev);
            return true;
        }
        if (!strcmp(sym, "GetCapture")) { ret_stdcall(c, 0, p->capture_hwnd); return true; }
        if (!strcmp(sym, "ReleaseCapture")) { p->capture_hwnd = 0; ret_stdcall(c, 0, 1u); return true; }
        if (!strcmp(sym, "TrackMouseEvent")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "ShowCursor")) {
            p->cursor_visible = arg_u32(c, 0) != 0;
            ret_stdcall(c, 1, p->cursor_visible ? 0u : 0xFFFFFFFFu);
            return true;
        }
        if (!strcmp(sym, "SetCursor")) { ret_stdcall(c, 1, arg_u32(c, 0)); return true; }
        if (!strcmp(sym, "LoadCursorA") || !strcmp(sym, "LoadCursorW") ||
            !strcmp(sym, "LoadIconA") || !strcmp(sym, "LoadIconW")) {
            ret_stdcall(c, 2, 0x00031001u);
            return true;
        }
        if (!strcmp(sym, "GetDC")) {
            ret_stdcall(c, 1, ww_gdi_get_window_dc(p, arg_u32(c, 0)));
            return true;
        }
        if (!strcmp(sym, "ReleaseDC")) {
            ww_gdi_free_dc(p, arg_u32(c, 1));
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "SetWindowPos")) {
            int32_t w = (int32_t)arg_u32(c, 4), h = (int32_t)arg_u32(c, 5);
            uint32_t flags = arg_u32(c, 6);
            if (!(flags & 1u) && w >= 640 && h >= 480 && w <= 2048 && h <= 2048) {
                p->screen_w = w; p->screen_h = h;
            }
            ret_stdcall(c, 7, 1u);
            return true;
        }
        if (!strcmp(sym, "MoveWindow")) {
            int32_t w = (int32_t)arg_u32(c, 3), h = (int32_t)arg_u32(c, 4);
            if (w >= 640 && h >= 480 && w <= 2048 && h <= 2048) {
                p->screen_w = w; p->screen_h = h;
            }
            ret_stdcall(c, 6, 1u);
            return true;
        }
        if (!strcmp(sym, "GetTopWindow")) {
            uint32_t hwnd = arg_u32(c, 0);
            ret_stdcall(c, 1, hwnd ? 0u : p->main_hwnd);
            return true;
        }
        if (!strcmp(sym, "ShowWindow")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "BringWindowToTop") || !strcmp(sym, "SetForegroundWindow") ||
            !strcmp(sym, "UpdateWindow") || !strcmp(sym, "SetActiveWindow") || !strcmp(sym, "SetFocus")) {
            ret_stdcall(c, 1, p->main_hwnd);
            return true;
        }
        if (!strcmp(sym, "GetWindowLongA") || !strcmp(sym, "GetWindowLongW")) {
            int32_t idx = (int32_t)arg_u32(c, 1);
            uint32_t v = (idx == -16) ? p->wnd_style : ((idx == -20) ? p->wnd_ex_style : p->wnd_user_data);
            ret_stdcall(c, 2, v);
            return true;
        }
        if (!strcmp(sym, "SetWindowLongA") || !strcmp(sym, "SetWindowLongW")) {
            int32_t idx = (int32_t)arg_u32(c, 1);
            uint32_t nv = arg_u32(c, 2), ov = 0;
            if (idx == -16) { ov = p->wnd_style; p->wnd_style = nv; }
            else if (idx == -20) { ov = p->wnd_ex_style; p->wnd_ex_style = nv; }
            else { ov = p->wnd_user_data; p->wnd_user_data = nv; }
            ret_stdcall(c, 3, ov);
            return true;
        }
        if (!strcmp(sym, "SetClassLongA") || !strcmp(sym, "SetClassLongW")) { ret_stdcall(c, 3, 0u); return true; }
        if (!strcmp(sym, "GetKeyState") || !strcmp(sym, "GetAsyncKeyState")) {
            uint32_t vk = arg_u32(c, 0) & 0xFFu;
            pthread_mutex_lock(&g_msg_lock);
            uint16_t st = (p->key_state[vk] & 0x80u) ? 0x8000u : 0u;
            pthread_mutex_unlock(&g_msg_lock);
            ret_stdcall(c, 1, (uint32_t)st);
            return true;
        }
        if (!strcmp(sym, "GetKeyboardState")) {
            uint32_t dst = arg_u32(c, 0);
            if (wwk_hooks_va_readable(p, dst, 256u)) {
                pthread_mutex_lock(&g_msg_lock);
                memcpy(c->mem + dst, p->key_state, 256);
                pthread_mutex_unlock(&g_msg_lock);
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "PostMessageA") || !strcmp(sym, "PostMessageW")) {
            ww_post_msg(p, arg_u32(c, 0), arg_u32(c, 1), arg_u32(c, 2), arg_u32(c, 3));
            ret_stdcall(c, 4, 1u);
            return true;
        }
        if (!strcmp(sym, "SendMessageA") || !strcmp(sym, "SendMessageW")) {
            uint32_t hwnd = arg_u32(c, 0), msg = arg_u32(c, 1), wp = arg_u32(c, 2), lp = arg_u32(c, 3);
            if (p->wndproc_va && hwnd == p->main_hwnd) {
                ww_call_guest_stdcall4(p, p->wndproc_va, hwnd, msg, wp, lp);
            }
            ret_stdcall(c, 4, 0u);
            return true;
        }
        if (!strcmp(sym, "PostQuitMessage")) {
            // Post WM_QUIT cleanly so Torque's sub_602940 message loop unwinds WinMain & saves prefs
            ww_post_msg(p, p->main_hwnd, 0x0012u, arg_u32(c, 0), 0u);
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "PeekMessageA") || !strcmp(sym, "PeekMessageW")) {
            uint32_t msg_va = arg_u32(c, 0);
            uint32_t flags = arg_u32(c, 4);
            // Pace instant touch taps (MOVE+DOWN+UP) across consecutive Torque frames
            if (p->btn_down_paced_frame == p->frame_count) {
                wwk_hooks_apply_camera_pad(p);
                ret_stdcall(c, 5, 0u);
                return true;
            }
            WWWinMsg m;
            if (ww_peek_msg(p, &m, (flags & 1u) != 0)) {
                if (msg_va) {
                    mem_wr32(c->mem, msg_va + 0u, m.hwnd);
                    mem_wr32(c->mem, msg_va + 4u, m.msg);
                    mem_wr32(c->mem, msg_va + 8u, m.wparam);
                    mem_wr32(c->mem, msg_va + 12u, m.lparam);
                    mem_wr32(c->mem, msg_va + 16u, m.time_ms);
                    mem_wr32(c->mem, msg_va + 20u, (uint32_t)m.pt_x);
                    mem_wr32(c->mem, msg_va + 24u, (uint32_t)m.pt_y);
                }
                if ((flags & 1u) != 0 && (m.msg == 0x0201u || m.msg == 0x0204u)) {
                    p->btn_down_paced_frame = p->frame_count;
                }
                ret_stdcall(c, 5, 1u);
            } else {
                // Re-apply analog camera pad right after WM_MOUSEMOVE drains (before MoveList::collectMove)
                wwk_hooks_apply_camera_pad(p);
                ret_stdcall(c, 5, 0u);
            }
            return true;
        }
        if (!strcmp(sym, "GetMessageA") || !strcmp(sym, "GetMessageW")) {
            uint32_t msg_va = arg_u32(c, 0);
            WWWinMsg m;
            if (ww_peek_msg(p, &m, true)) {
                if (msg_va) {
                    mem_wr32(c->mem, msg_va + 0u, m.hwnd);
                    mem_wr32(c->mem, msg_va + 4u, m.msg);
                    mem_wr32(c->mem, msg_va + 8u, m.wparam);
                    mem_wr32(c->mem, msg_va + 12u, m.lparam);
                    mem_wr32(c->mem, msg_va + 16u, m.time_ms);
                    mem_wr32(c->mem, msg_va + 20u, (uint32_t)m.pt_x);
                    mem_wr32(c->mem, msg_va + 24u, (uint32_t)m.pt_y);
                }
                ret_stdcall(c, 4, m.msg == 0x0012u ? 0u : 1u);
            } else {
                ret_stdcall(c, 4, 0u);
            }
            return true;
        }
        if (!strcmp(sym, "TranslateMessage")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "DispatchMessageA") || !strcmp(sym, "DispatchMessageW")) {
            uint32_t msg_va = arg_u32(c, 0);
            if (msg_va && p->wndproc_va) {
                uint32_t hwnd = mem_rd32(c->mem, msg_va + 0u);
                uint32_t msg  = mem_rd32(c->mem, msg_va + 4u);
                uint32_t wp   = mem_rd32(c->mem, msg_va + 8u);
                uint32_t lp   = mem_rd32(c->mem, msg_va + 12u);
                ww_call_guest_stdcall4(p, p->wndproc_va, hwnd, msg, wp, lp);
                // Immediately override any PC mouse edge-scroll latched by PlayGui::onMouseMove
                // during or after lasso-box drags near the left/right edges in pure touch mode!
                if (msg == 0x0200u || msg == 0x0201u || msg == 0x0202u) {
                    wwk_hooks_apply_camera_pad(p);
                }
            }
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "MsgWaitForMultipleObjects")) {
            ret_stdcall(c, 5, 0u); // WAIT_OBJECT_0
            return true;
        }
        if (!strcmp(sym, "MessageBoxA") || !strcmp(sym, "MessageBoxW")) {
            bool wide = !strcmp(sym, "MessageBoxW");
            char text[512], cap[256];
            if (wide) {
                read_wstr(c, arg_u32(c, 1), text, sizeof(text));
                read_wstr(c, arg_u32(c, 2), cap, sizeof(cap));
            } else {
                read_cstr(c, arg_u32(c, 1), text, sizeof(text));
                read_cstr(c, arg_u32(c, 2), cap, sizeof(cap));
            }
            uint32_t flags = arg_u32(c, 3);
            fprintf(stderr, "[WWK] %s('%s', '%s', flags=0x%x)\n", sym, cap, text, flags);
            int rc = (flags & 0x0Fu) == 4u ? 6 : 1; // IDYES(6) for MB_YESNO, else IDOK(1)
            if (p->on_messagebox) rc = p->on_messagebox(p->cb_user, cap, text, flags);
            ret_stdcall(c, 4, (uint32_t)rc);
            return true;
        }
    }

    // ======== SHELL32.dll, shfolder.dll & unicows.dll ========
    if (strcasecmp(dll, "SHELL32.dll") == 0 || strcasecmp(dll, "SHELL32") == 0 ||
        strcasecmp(dll, "shfolder.dll") == 0 || strcasecmp(dll, "shfolder") == 0 ||
        strcasecmp(dll, "unicows.dll") == 0 || strcasecmp(dll, "unicows") == 0) {
        if (!strcmp(sym, "SHGetSpecialFolderLocation")) {
            uint32_t csidl = arg_u32(c, 1) & 0xFFu;
            uint32_t ppidl = arg_u32(c, 2);
            uint32_t pidl = ww_heap_alloc(p, 8u, true);
            if (pidl) {
                mem_wr32(c->mem, pidl + 0u, 0x5049444Cu); // 'PIDL'
                mem_wr32(c->mem, pidl + 4u, csidl);
            }
            if (ppidl) mem_wr32(c->mem, ppidl, pidl);
            ret_stdcall(c, 3, pidl ? 0u : 0x8007000Eu); // S_OK or E_OUTOFMEMORY
            return true;
        }
        if (!strcmp(sym, "SHGetPathFromIDListA") || !strcmp(sym, "SHGetPathFromIDListW")) {
            uint32_t pidl = arg_u32(c, 0);
            uint32_t out_va = arg_u32(c, 1);
            uint32_t csidl = 0x05u;
            if (pidl && wwk_hooks_va_readable(p, pidl, 8u) && mem_rd32(c->mem, pidl) == 0x5049444Cu) {
                csidl = mem_rd32(c->mem, pidl + 4u);
            }
            const char* target = (csidl == 0x23u) ? "C:\\WestwardKingdomsDownload" : "C:\\WestwardKingdomsSave";
            if (out_va) {
                if (!strcmp(sym, "SHGetPathFromIDListW")) write_wstr(c, out_va, 260u, target);
                else write_cstr(c, out_va, 260u, target);
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "SHGetSpecialFolderPathA") || !strcmp(sym, "SHGetSpecialFolderPathW")) {
            uint32_t out_va = arg_u32(c, 1);
            uint32_t csidl = arg_u32(c, 2) & 0xFFu;
            const char* target = (csidl == 0x23u) ? "C:\\WestwardKingdomsDownload" : "C:\\WestwardKingdomsSave";
            if (!strcmp(sym, "SHGetSpecialFolderPathW")) write_wstr(c, out_va, 260u, target);
            else write_cstr(c, out_va, 260u, target);
            ret_stdcall(c, 4, 1u);
            return true;
        }
        if (!strcmp(sym, "SHGetFolderPathA") || !strcmp(sym, "SHGetFolderPathW")) {
            uint32_t csidl = arg_u32(c, 1) & 0xFFu;
            uint32_t out_va = arg_u32(c, 4);
            const char* target = (csidl == 0x23u) ? "C:\\WestwardKingdomsDownload" : "C:\\WestwardKingdomsSave";
            if (!strcmp(sym, "SHGetFolderPathW")) write_wstr(c, out_va, 260u, target);
            else write_cstr(c, out_va, 260u, target);
            ret_stdcall(c, 5, 0u); // S_OK
            return true;
        }
        if (!strcmp(sym, "ShellExecuteA") || !strcmp(sym, "ShellExecuteW")) {
            char file[512];
            if (!strcmp(sym, "ShellExecuteW")) read_wstr(c, arg_u32(c, 2), file, sizeof(file));
            else read_cstr(c, arg_u32(c, 2), file, sizeof(file));
            if (p->on_open_help) p->on_open_help(p->cb_user, file);
            ret_stdcall(c, 6, 33u);
            return true;
        }
        if (!strcmp(sym, "ShellExecuteExA") || !strcmp(sym, "ShellExecuteExW")) {
            if (p->on_open_help) p->on_open_help(p->cb_user, "help/help.htm");
            ret_stdcall(c, 1, 1u);
            return true;
        }
    }

    // ======== SHLWAPI.dll ========
    if (strcasecmp(dll, "SHLWAPI.dll") == 0 || strcasecmp(dll, "SHLWAPI") == 0) {
        if (!strcmp(sym, "PathIsDirectoryA") || !strcmp(sym, "PathIsDirectoryW")) {
            char path[512];
            if (!strcmp(sym, "PathIsDirectoryW")) read_wstr(c, arg_u32(c, 0), path, sizeof(path));
            else read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            bool is_dir = false;
            bool ex = path[0] && ww_vfs_exists(p, path, &is_dir);
            ret_stdcall(c, 1, (ex && is_dir) ? 16u : 0u);
            return true;
        }
        if (!strcmp(sym, "PathFileExistsA") || !strcmp(sym, "PathFileExistsW")) {
            char path[512];
            if (!strcmp(sym, "PathFileExistsW")) read_wstr(c, arg_u32(c, 0), path, sizeof(path));
            else read_cstr(c, arg_u32(c, 0), path, sizeof(path));
            bool is_dir = false;
            ret_stdcall(c, 1, (path[0] && ww_vfs_exists(p, path, &is_dir)) ? 1u : 0u);
            return true;
        }
    }

    // ======== ole32.dll ========
    if (strcasecmp(dll, "ole32.dll") == 0 || strcasecmp(dll, "ole32") == 0) {
        if (!strcmp(sym, "CoInitialize") || !strcmp(sym, "OleInitialize")) { ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "CoUninitialize") || !strcmp(sym, "OleUninitialize")) { ret_stdcall(c, 0, 0u); return true; }
        if (!strcmp(sym, "CoTaskMemFree")) {
            uint32_t pv = arg_u32(c, 0);
            if (pv) ww_heap_free(p, pv);
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "CoCreateInstance")) {
            uint32_t ppv = arg_u32(c, 4);
            if (ppv && wwk_hooks_va_readable(p, ppv, 4u)) mem_wr32(c->mem, ppv, 0u);
            ret_stdcall(c, 5, 0x80040154u); // REGDB_E_CLASSNOTREG (clean offline mode for slgwcsvs.dll)
            return true;
        }
    }

    // ======== OLEAUT32.dll ========
    if (strcasecmp(dll, "OLEAUT32.dll") == 0 || strcasecmp(dll, "OLEAUT32") == 0) {
        if (!strcmp(sym, "SysAllocString")) {
            uint32_t psz = arg_u32(c, 0);
            if (!psz || !wwk_hooks_va_readable(p, psz, 2u)) {
                ret_stdcall(c, 1, 0u);
                return true;
            }
            uint32_t wlen = 0u;
            while (mem_rd16(c->mem, psz + wlen * 2u) != 0u && wlen < 65535u) wlen++;
            uint32_t byte_len = wlen * 2u;
            uint32_t raw = ww_heap_alloc(p, 4u + byte_len + 2u, true);
            if (!raw) {
                ret_stdcall(c, 1, 0u);
                return true;
            }
            mem_wr32(c->mem, raw, byte_len);
            if (byte_len > 0u) memcpy(c->mem + raw + 4u, c->mem + psz, byte_len);
            mem_wr16(c->mem, raw + 4u + byte_len, 0u);
            ret_stdcall(c, 1, raw + 4u);
            return true;
        }
        if (!strcmp(sym, "SysFreeString")) {
            uint32_t bstr = arg_u32(c, 0);
            if (bstr >= WW_HEAP_START + 4u && bstr < WW_HEAP_LIMIT) {
                ww_heap_free(p, bstr - 4u);
            }
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "VariantClear")) {
            uint32_t pvarg = arg_u32(c, 0);
            if (pvarg && wwk_hooks_va_readable(p, pvarg, 16u)) {
                uint16_t vt = mem_rd16(c->mem, pvarg);
                if (vt == 8u) { // VT_BSTR
                    uint32_t bstr = mem_rd32(c->mem, pvarg + 8u);
                    if (bstr >= WW_HEAP_START + 4u && bstr < WW_HEAP_LIMIT) {
                        ww_heap_free(p, bstr - 4u);
                    }
                }
                memset(c->mem + pvarg, 0, 16u);
            }
            ret_stdcall(c, 1, 0u); // S_OK
            return true;
        }
    }

    // ======== slgwcsvs.dll (Sandlot Web/Client Services COM DLL — clean offline stub) ========
    if (strcasecmp(dll, "slgwcsvs.dll") == 0 || strcasecmp(dll, "slgwcsvs") == 0) {
        if (!strcmp(sym, "DllGetClassObject")) {
            uint32_t ppv = arg_u32(c, 2);
            if (ppv && wwk_hooks_va_readable(p, ppv, 4u)) mem_wr32(c->mem, ppv, 0u);
            ret_stdcall(c, 3, 0x80040111u); // CLASS_E_CLASSNOTAVAILABLE
            return true;
        }
        if (!strcmp(sym, "DllCanUnloadNow") || !strcmp(sym, "DllRegisterServer") || !strcmp(sym, "DllUnregisterServer")) {
            ret_stdcall(c, 0, 0u); // S_OK
            return true;
        }
    }

    if (wwk_win32_ext_call(p, sym)) return true;
    return false;
}
