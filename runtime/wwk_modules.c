/* Synthetic PE32 module images for LoadLibraryA / GetModuleHandleA.
 *
 * Torque walks module handles as real PE32 images ([handle+0x3C] -> OptionalHeader
 * -> DataDirectory[0] -> Export Directory) in addition to calling GetProcAddress.
 * Each loaded module receives a page-aligned synthetic PE32 image with an ASCII-sorted
 * export directory whose function RVAs resolve directly to our O(1) thunk table.
 */
#include "wwk_host.h"
#include "wwk_export_names.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define WWK_MOD_BASE0    0x70000000u
#define WWK_MOD_STRIDE   0x00400000u
#define WWK_MOD_CODE_RVA 0x1000u
#define WWK_MOD_SEC_OFF  0x138u   /* 0x58 optional header + 0xE0 */

static void put16(uint8_t* b, uint32_t o, uint16_t v) {
    b[o] = (uint8_t)v;
    b[o + 1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t* b, uint32_t o, uint32_t v) {
    b[o] = (uint8_t)v;
    b[o + 1] = (uint8_t)(v >> 8);
    b[o + 2] = (uint8_t)(v >> 16);
    b[o + 3] = (uint8_t)(v >> 24);
}

static bool is_gl_dll(const char* d) {
    return !strcasecmp(d, "opengl32") || !strcasecmp(d, "opengl32.dll") ||
           !strcasecmp(d, "glu32") || !strcasecmp(d, "glu32.dll") ||
           !strcasecmp(d, "opengl2d3d") || !strcasecmp(d, "opengl2d3d.dll") ||
           !strcasecmp(d, "glu2d3d") || !strcasecmp(d, "glu2d3d.dll");
}

static bool is_al_dll(const char* d) {
    return !strcasecmp(d, "openal32") || !strcasecmp(d, "openal32.dll") ||
           !strcasecmp(d, "wrap_oal") || !strcasecmp(d, "wrap_oal.dll");
}

/* Route GL/GLU/AL export names to their owning subsystem even when looked up
 * through another module's synthetic export table. */
static const char* implementing_dll(const char* module, const char* name) {
    const char* n = (name[0] == '_') ? name + 1 : name;
    if (!strncmp(n, "gl", 2) || !strncmp(n, "wgl", 3) || !strncmp(n, "glu", 3) ||
        !strcmp(n, "dxLostSurface")) {
        return is_gl_dll(module) ? module : "opengl32.dll";
    }
    if (!strncmp(n, "al", 2) || !strncmp(n, "alc", 3)) {
        return is_al_dll(module) ? module : "OpenAL32.dll";
    }
    return module;
}

static bool build_image(WWProcess* p, uint32_t base, const char* dll) {
    const unsigned n = k_wwk_export_name_count;
    const uint32_t dir_rva = WWK_MOD_CODE_RVA;
    const uint32_t funcs_rva = dir_rva + 40u;
    const uint32_t names_rva = funcs_rva + 4u * n;
    const uint32_t ords_rva = names_rva + 4u * n;
    const uint32_t strs_rva = ords_rva + 2u * n;

    size_t strs_len = 0;
    for (unsigned i = 0; i < n; i++) strs_len += strlen(k_wwk_export_names[i]) + 1;
    const size_t dll_len = strlen(dll) + 1;
    const uint32_t dll_rva = strs_rva + (uint32_t)strs_len;
    const uint32_t total = dll_rva + (uint32_t)dll_len;
    const uint32_t span = (total + 0xFFFu) & ~0xFFFu;

    if (!ww_guest_protect_rw(p, base, span)) return false;
    uint8_t* img = p->cpu.mem + base;
    memset(img, 0, span);

    /* DOS header */
    img[0] = 'M';
    img[1] = 'Z';
    put32(img, 0x3C, 0x40u); /* e_lfanew */

    /* PE signature + COFF file header */
    img[0x40] = 'P';
    img[0x41] = 'E';
    put16(img, 0x44, 0x014Cu);  /* Machine: i386 */
    put16(img, 0x46, 1u);       /* NumberOfSections */
    put16(img, 0x54, 0x00E0u);  /* SizeOfOptionalHeader */
    put16(img, 0x56, 0x2102u);  /* EXECUTABLE_IMAGE | 32BIT_MACHINE | DLL */

    /* PE32 Optional header at 0x58 */
    put16(img, 0x58, 0x010Bu);  /* Magic: PE32 */
    put32(img, 0x5C, span);     /* SizeOfCode */
    put32(img, 0x6C, dir_rva);  /* BaseOfCode */
    put32(img, 0x74, base);     /* ImageBase */
    put32(img, 0x78, 0x1000u);  /* SectionAlignment */
    put32(img, 0x7C, 0x1000u);  /* FileAlignment */
    put16(img, 0x80, 4u);       /* MajorOperatingSystemVersion */
    put16(img, 0x88, 4u);       /* MajorSubsystemVersion */
    put32(img, 0x90, span);     /* SizeOfImage */
    put32(img, 0x94, WWK_MOD_CODE_RVA); /* SizeOfHeaders */
    put16(img, 0x9C, 2u);       /* Subsystem: GUI */
    put32(img, 0xB4, 16u);      /* NumberOfRvaAndSizes */
    put32(img, 0xB8, dir_rva);  /* DataDirectory[0].VirtualAddress */
    put32(img, 0xBC, 40u);      /* DataDirectory[0].Size (40 so thunk RVAs aren't seen as forwarders) */

    /* One section covering headers + export table */
    memcpy(img + WWK_MOD_SEC_OFF, ".rdata", 6);
    put32(img, WWK_MOD_SEC_OFF + 0x08, total - dir_rva);
    put32(img, WWK_MOD_SEC_OFF + 0x0C, dir_rva);
    put32(img, WWK_MOD_SEC_OFF + 0x10, total - dir_rva);
    put32(img, WWK_MOD_SEC_OFF + 0x14, dir_rva);
    put32(img, WWK_MOD_SEC_OFF + 0x24, 0x40000040u);

    /* Export directory */
    put32(img, dir_rva + 0x0C, dll_rva);
    put32(img, dir_rva + 0x10, 1u);
    put32(img, dir_rva + 0x14, n);
    put32(img, dir_rva + 0x18, n);
    put32(img, dir_rva + 0x1C, funcs_rva);
    put32(img, dir_rva + 0x20, names_rva);
    put32(img, dir_rva + 0x24, ords_rva);

    uint32_t off = strs_rva;
    for (unsigned i = 0; i < n; i++) {
        const char* nm = k_wwk_export_names[i];
        const size_t len = strlen(nm) + 1;
        const uint32_t thunk = ww_register_thunk(p, implementing_dll(dll, nm), nm);
        put32(img, funcs_rva + 4u * i, thunk - base);
        put32(img, names_rva + 4u * i, off);
        memcpy(img + off, nm, len);
        off += (uint32_t)len;
        put16(img, ords_rva + 2u * i, (uint16_t)i);
    }
    memcpy(img + dll_rva, dll, dll_len);

    if (getenv("WWK_DUMP_MODULE")) {
        char path[256];
        snprintf(path, sizeof(path), "%s/%.*s.bin", getenv("WWK_DUMP_MODULE"),
                 (int)strcspn(dll, "."), dll);
        FILE* f = fopen(path, "wb");
        if (f) {
            fwrite(img, 1, span, f);
            fclose(f);
        }
    }
    return true;
}

uint32_t ww_module_load(WWProcess* p, const char* dll) {
    char name[64];
    snprintf(name, sizeof(name), "%s", (dll && dll[0]) ? dll : "KERNEL32.DLL");
    for (uint32_t i = 0; i < p->module_count; i++) {
        if (!strcasecmp(p->modules[i].name, name)) return p->modules[i].base;
    }
    if (p->module_count >= WWK_MOD_MAX) {
        fprintf(stderr, "[WWK] module table full, cannot load %s\n", name);
        return 0;
    }
    const uint32_t idx = p->module_count;
    const uint32_t base = WWK_MOD_BASE0 + idx * WWK_MOD_STRIDE;
    snprintf(p->modules[idx].name, sizeof(p->modules[idx].name), "%s", name);
    p->modules[idx].base = base;
    if (!build_image(p, base, p->modules[idx].name)) return 0;
    p->module_count++;
    return base;
}

const char* ww_module_name(WWProcess* p, uint32_t base) {
    for (uint32_t i = 0; i < p->module_count; i++) {
        if (p->modules[i].base == base) return p->modules[i].name;
    }
    return "KERNEL32.DLL";
}
