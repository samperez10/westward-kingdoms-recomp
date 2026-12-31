#include "wwk_runtime.h"
#include "wwk_images.h"
#include "wwk_host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void wwk_exe_dispatch(CpuContext* ctx, uint32_t va);
void (*wwk_exe_resolve(uint32_t va))(CpuContext*);

/* Zero-overhead crash diagnostics: store raw pointers/args & indirect call ring on the hot path,
 * format strings only when dumping a crash/trap or tracing. */
uint32_t g_wwk_last_va;
const char* g_wwk_last_dll;
const char* g_wwk_last_sym;
WWImportRingEntry g_wwk_import_ring[WW_IMPORT_RING_LEN];
unsigned g_wwk_import_ring_pos;
uint32_t g_wwk_call_ring[WW_CALL_RING_LEN];
unsigned g_wwk_call_pos;
uint32_t g_wwk_esp_now;
uint32_t g_wwk_esp_high;
unsigned g_wwk_import_count;

void wwk_dump_call_ring(FILE* out) {
    if (!out) out = stderr;
    if (g_wwk_call_pos == 0u) return;
    fprintf(out, "  indirect calls (last 32):");
    unsigned avail = g_wwk_call_pos < 32u ? g_wwk_call_pos : 32u;
    unsigned start = g_wwk_call_pos - avail;
    for (unsigned i = start; i < g_wwk_call_pos; i++) {
        fprintf(out, " %08x", g_wwk_call_ring[i & (WW_CALL_RING_LEN - 1u)]);
    }
    fprintf(out, "\n");
}

void wwk_dump_import_ring(FILE* out) {
    if (!out) out = stderr;
    fprintf(out, "  recent imports:");
    unsigned avail = g_wwk_import_ring_pos < 16u ? g_wwk_import_ring_pos : 16u;
    unsigned start = g_wwk_import_ring_pos - avail;
    for (unsigned i = start; i < g_wwk_import_ring_pos; i++) {
        const WWImportRingEntry* e = &g_wwk_import_ring[i & (WW_IMPORT_RING_LEN - 1u)];
        fprintf(out, " %s!%s(%x,%x,%x)@%x",
                e->dll ? e->dll : "?", e->sym ? e->sym : "?",
                e->arg0, e->arg1, e->arg2, e->caller);
    }
    fprintf(out, "\n");
}

void wwk_dump_guest_backtrace(const CpuContext* ctx, FILE* out) {
    if (!ctx || !ctx->mem) return;
    if (!out) out = stderr;
    fprintf(out, "  guest stack (.text 0x%08x..0x%08x):", WWK_TEXT_LO, WWK_TEXT_HI);
    int shown = 0;
    for (uint32_t off = 0u; off < 1024u && shown < 20; off += 4u) {
        uint32_t sp = ctx->esp + off;
        if (sp < WW_STACK_BASE || sp >= WW_STACK_BASE + WW_STACK_SIZE - 4u) break;
        uint32_t v = mem_rd32(ctx->mem, sp);
        if (v >= WWK_TEXT_LO && v < WWK_TEXT_HI) {
            fprintf(out, " [+%x]=0x%08x", off, v);
            shown++;
        }
    }
    fprintf(out, "\n");
}

static inline void record_import(CpuContext* ctx, const char* dll, const char* sym) {
    g_wwk_last_dll = dll;
    g_wwk_last_sym = sym;
    g_wwk_esp_now = ctx->esp;
    g_wwk_import_count++;
    if (ctx->esp > g_wwk_esp_high) g_wwk_esp_high = ctx->esp;
    WWImportRingEntry* e = &g_wwk_import_ring[g_wwk_import_ring_pos++ & (WW_IMPORT_RING_LEN - 1u)];
    e->dll = dll;
    e->sym = sym;
    e->caller = mem_rd32(ctx->mem, ctx->esp);
    e->arg0 = mem_rd32(ctx->mem, ctx->esp + 4u);
    e->arg1 = mem_rd32(ctx->mem, ctx->esp + 8u);
    e->arg2 = mem_rd32(ctx->mem, ctx->esp + 12u);
}

static bool is_gl_dll_name(const char* dll) {
    return !strcasecmp(dll, "opengl32") || !strcasecmp(dll, "opengl32.dll") ||
           !strcasecmp(dll, "glu32") || !strcasecmp(dll, "glu32.dll") ||
           !strcasecmp(dll, "opengl2d3d") || !strcasecmp(dll, "opengl2d3d.dll") ||
           !strcasecmp(dll, "glu2d3d") || !strcasecmp(dll, "glu2d3d.dll");
}

static bool is_al_dll_name(const char* dll) {
    return !strcasecmp(dll, "openal32") || !strcasecmp(dll, "openal32.dll") ||
           !strcasecmp(dll, "wrap_oal") || !strcasecmp(dll, "wrap_oal.dll");
}

void recomp_dispatch_external(CpuContext* ctx, uint32_t va) {
    WWProcess* p = (WWProcess*)ctx;
    if (__builtin_expect(ww_dispatch_external(p, va), 1)) return;
    recomp_unimplemented(ctx, va, "unresolved indirect call target");
}

static inline bool is_canvas_render_frame(uint32_t va) {
    // Verified directly in Westward_Kingdoms.exe:
    //   GuiEffectCanvas::renderFrame = 0x00607020 (vtable 0x00839df4 + 0x180)
    //   GuiCanvas::renderFrame       = 0x005c8c40 (vtable 0x0082df8c + 0x180)
    return va == 0x00607020u || va == 0x005c8c40u;
}

void recomp_dispatch(CpuContext* ctx, uint32_t va) {
    g_wwk_last_va = va;
    g_wwk_call_ring[g_wwk_call_pos++ & (WW_CALL_RING_LEN - 1u)] = va;
    if (__builtin_expect(is_canvas_render_frame(va), 0)) {
        wwk_hooks_pre_render((WWProcess*)ctx);
    }
    if (__builtin_expect(va - WWK_EXE_IMAGE_BASE < WWK_EXE_IMAGE_SIZE, 1)) {
        wwk_exe_dispatch(ctx, va);
    } else {
        recomp_dispatch_external(ctx, va);
    }
}

/* Fast-path inline-cached indirect call resolver:
 *  - Static .text functions (except hooked GuiEffectCanvas/GuiCanvas::renderFrame) are cached
 *    into the callsite's monomorphic PIC slot for 2-cycle dispatch on subsequent C++ vtable calls.
 *  - Dynamic thunks (GL/AL/Win32) bypass wwk_exe_resolve completely via O(1) array lookup. */
void recomp_dispatch_ic(CpuContext* ctx, uint32_t va, uint32_t* ic_va, void (**ic_fn)(CpuContext*)) {
    g_wwk_last_va = va;
    g_wwk_call_ring[g_wwk_call_pos++ & (WW_CALL_RING_LEN - 1u)] = va;
    if (__builtin_expect(is_canvas_render_frame(va), 0)) {
        wwk_hooks_pre_render((WWProcess*)ctx);
        wwk_exe_dispatch(ctx, va);
        return;
    }
    if (__builtin_expect(va - WWK_EXE_IMAGE_BASE < WWK_EXE_IMAGE_SIZE, 1)) {
        void (*fn)(CpuContext*) = wwk_exe_resolve(va);
        if (__builtin_expect(fn != NULL, 1)) {
            *ic_va = va;
            *ic_fn = fn;
            fn(ctx);
            return;
        }
    }
    recomp_dispatch_external(ctx, va);
}

void recomp_import_call(CpuContext* ctx, uint32_t iat_va, const char* dll, const char* sym) {
    WWProcess* p = (WWProcess*)ctx;
    record_import(ctx, dll, sym);
    if (__builtin_expect(p->trace_imports, 0)) {
        const WWImportRingEntry* e = &g_wwk_import_ring[(g_wwk_import_ring_pos - 1u) & (WW_IMPORT_RING_LEN - 1u)];
        fprintf(stderr, "[IMP] %s!%s(%x, %x, %x) @%08x esp=%08x\n",
                dll ? dll : "?", sym ? sym : "?", e->arg0, e->arg1, e->arg2, e->caller, ctx->esp);
    }
    if (dll) {
        if ((dll[0] == 'K' || dll[0] == 'k') && ww_win32_call(p, dll, sym)) return;
        if (is_gl_dll_name(dll) && wwk_gl_dynamic_call(p, dll, sym)) return;
        if (is_al_dll_name(dll) && wwk_al_dynamic_call(p, dll, sym)) return;
        if (ww_gdi_call(p, dll, sym)) return;
        if (ww_win32_call(p, dll, sym)) return;
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "unimplemented import %s!%s", dll ? dll : "?", sym ? sym : "?");
    recomp_unimplemented(ctx, iat_va, msg);
}

void recomp_cpuid(CpuContext* ctx) {
    uint32_t leaf = ctx->eax;
    if (leaf == 0) {
        ctx->eax = 1;
        ctx->ebx = 0x756e6547u; // "Genu"
        ctx->edx = 0x49656e69u; // "ineI"
        ctx->ecx = 0x6c65746eu; // "ntel"
    } else if (leaf == 1) {
        ctx->eax = 0x000006F6u;
        ctx->ebx = 0;
        ctx->ecx = 0;
        // FPU | CMOV | MMX | SSE | SSE2
        ctx->edx = (1u << 0) | (1u << 15) | (1u << 23) | (1u << 25) | (1u << 26);
    } else {
        ctx->eax = ctx->ebx = ctx->ecx = ctx->edx = 0;
    }
}

void recomp_unimplemented(CpuContext* ctx, uint32_t va, const char* msg) {
    WWProcess* p = (WWProcess*)ctx;
    uint32_t ret0 = (ctx->esp >= WW_STACK_BASE && ctx->esp < WW_STACK_TOP) ? mem_rd32(ctx->mem, ctx->esp) : 0;
    snprintf(p->last_error, sizeof(p->last_error),
             "Trap at 0x%08x (ret=0x%08x esp=0x%08x eax=0x%08x ecx=0x%08x last=%s!%s): %s",
             va, ret0, ctx->esp, ctx->eax, ctx->ecx,
             g_wwk_last_dll ? g_wwk_last_dll : "?", g_wwk_last_sym ? g_wwk_last_sym : "?",
             msg ? msg : "unknown");
    fprintf(stderr, "[WWKRecomp] FATAL: %s\n", p->last_error);
    fprintf(stderr, "  regs: eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x edi=%08x ebp=%08x esp=%08x\n",
            ctx->eax, ctx->ebx, ctx->ecx, ctx->edx, ctx->esi, ctx->edi, ctx->ebp, ctx->esp);
    wwk_dump_call_ring(stderr);
    wwk_dump_import_ring(stderr);
    wwk_dump_guest_backtrace(ctx, stderr);
    if (p->on_error) p->on_error(p->cb_user, p->last_error);
    p->exited = true;
    p->exit_code = -1;
    if (p->exit_jb_valid) {
        longjmp(p->exit_jb, 1);
    }
    abort();
}
