/* GDI32 shim for Westward Kingdoms (Torque Engine).
 *
 * Covers the 11 static GDI32 imports (CreateCompatibleBitmap, CreateCompatibleDC,
 * DeleteObject, GetDeviceCaps, GetDeviceGammaRamp, GetStockObject, SelectObject,
 * SetBkColor, SetDeviceGammaRamp, SetPixelFormat, SetTextColor) plus dynamic
 * pixel-format / SwapBuffers / font probes (ChoosePixelFormat, DescribePixelFormat,
 * SwapBuffers, CreateFontA/W, CreateFontIndirectA/W, DeleteDC, GetTextMetricsA/W,
 * GetTextExtentPoint32A/W, TextOutA/W, GetDIBits, CreateDIBSection).
 */
#include "wwk_host.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define WW_MAX_GDI_OBJS 256
#define WW_MAX_DCS      64

typedef struct {
    bool used;
    int height;
    int weight;
    char face[64];
} WWGdiFont;

typedef struct {
    bool used;
    uint32_t hwnd;
    uint32_t sel_obj;
    uint32_t text_color;
    uint32_t bk_color;
    int width;
    int height;
    uint32_t dib_bits_va;
} WWGdiDc;

typedef struct {
    WWGdiFont fonts[WW_MAX_GDI_OBJS];
    WWGdiDc dcs[WW_MAX_DCS];
    uint16_t gamma_ramp[3][256];
} WWGdiState;

// Compact 5x7 ASCII bitmap font for GDI glyph rasterization (Torque font generator)
static const uint8_t k_font5x7[95][5] = {
    {0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x5F,0x00,0x00},{0x00,0x07,0x00,0x07,0x00},
    {0x14,0x7F,0x14,0x7F,0x14},{0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},
    {0x36,0x49,0x55,0x22,0x50},{0x00,0x05,0x03,0x00,0x00},{0x00,0x1C,0x22,0x41,0x00},
    {0x00,0x41,0x22,0x1C,0x00},{0x14,0x08,0x3E,0x08,0x14},{0x08,0x08,0x3E,0x08,0x08},
    {0x00,0x50,0x30,0x00,0x00},{0x08,0x08,0x08,0x08,0x08},{0x00,0x60,0x60,0x00,0x00},
    {0x20,0x10,0x08,0x04,0x02},{0x3E,0x51,0x49,0x45,0x3E},{0x00,0x42,0x7F,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},{0x18,0x14,0x12,0x7F,0x10},
    {0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},{0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},{0x00,0x36,0x36,0x00,0x00},
    {0x00,0x56,0x36,0x00,0x00},{0x08,0x14,0x22,0x41,0x00},{0x14,0x14,0x14,0x14,0x14},
    {0x00,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},{0x32,0x49,0x79,0x41,0x3E},
    {0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},{0x3E,0x41,0x41,0x41,0x22},
    {0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},{0x7F,0x09,0x09,0x09,0x01},
    {0x3E,0x41,0x49,0x49,0x7A},{0x7F,0x08,0x08,0x08,0x7F},{0x00,0x41,0x7F,0x41,0x00},
    {0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},{0x7F,0x40,0x40,0x40,0x40},
    {0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},{0x3E,0x41,0x41,0x41,0x3E},
    {0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},{0x7F,0x09,0x19,0x29,0x46},
    {0x46,0x49,0x49,0x49,0x31},{0x01,0x01,0x7F,0x01,0x01},{0x3F,0x40,0x40,0x40,0x3F},
    {0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},{0x63,0x14,0x08,0x14,0x63},
    {0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},{0x00,0x7F,0x41,0x41,0x00},
    {0x02,0x04,0x08,0x10,0x20},{0x00,0x41,0x41,0x7F,0x00},{0x04,0x02,0x01,0x02,0x04},
    {0x40,0x40,0x40,0x40,0x40},{0x00,0x01,0x02,0x04,0x00},{0x20,0x54,0x54,0x54,0x78},
    {0x7F,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},{0x38,0x44,0x44,0x48,0x7F},
    {0x38,0x54,0x54,0x54,0x18},{0x08,0x7E,0x09,0x01,0x02},{0x0C,0x52,0x52,0x52,0x3E},
    {0x7F,0x08,0x04,0x04,0x78},{0x00,0x44,0x7D,0x40,0x00},{0x20,0x40,0x44,0x3D,0x00},
    {0x7F,0x10,0x28,0x44,0x00},{0x00,0x41,0x7F,0x40,0x00},{0x7C,0x04,0x18,0x04,0x78},
    {0x7C,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},{0x7C,0x14,0x14,0x14,0x08},
    {0x08,0x14,0x14,0x18,0x7C},{0x7C,0x08,0x04,0x04,0x08},{0x48,0x54,0x54,0x54,0x20},
    {0x04,0x3F,0x44,0x40,0x20},{0x3C,0x40,0x40,0x20,0x7C},{0x1C,0x20,0x40,0x20,0x1C},
    {0x3C,0x40,0x30,0x40,0x3C},{0x44,0x28,0x10,0x28,0x44},{0x0C,0x50,0x50,0x50,0x3C},
    {0x44,0x64,0x54,0x4C,0x44},{0x00,0x08,0x36,0x41,0x00},{0x00,0x00,0x7F,0x00,0x00},
    {0x00,0x41,0x36,0x08,0x00},{0x10,0x08,0x08,0x10,0x08},
};

void ww_gdi_init(WWProcess* p) {
    WWGdiState* g = (WWGdiState*)calloc(1, sizeof(WWGdiState));
    p->gdi_state = g;
    if (!g) return;
    g->fonts[1].used = true;
    g->fonts[1].height = 14;
    g->fonts[1].weight = 400;
    strcpy(g->fonts[1].face, "Arial");
    for (int ch = 0; ch < 3; ch++) {
        for (int i = 0; i < 256; i++) {
            g->gamma_ramp[ch][i] = (uint16_t)(i << 8);
        }
    }
}

void ww_gdi_shutdown(WWProcess* p) {
    free(p->gdi_state);
    p->gdi_state = NULL;
}

static uint32_t alloc_dc_slot(WWProcess* p, uint32_t hwnd) {
    WWGdiState* g = (WWGdiState*)p->gdi_state;
    if (!g) return 0;
    for (int i = 1; i < WW_MAX_DCS; i++) {
        if (!g->dcs[i].used) {
            memset(&g->dcs[i], 0, sizeof(WWGdiDc));
            g->dcs[i].used = true;
            g->dcs[i].hwnd = hwnd;
            g->dcs[i].sel_obj = 0x80000001u;
            g->dcs[i].text_color = 0x00FFFFFFu;
            g->dcs[i].bk_color = 0x00000000u;
            return 0x81000000u + (uint32_t)i;
        }
    }
    return 0;
}

uint32_t ww_gdi_get_window_dc(WWProcess* p, uint32_t hwnd) {
    return alloc_dc_slot(p, hwnd);
}

void ww_gdi_free_dc(WWProcess* p, uint32_t hdc) {
    WWGdiState* g = (WWGdiState*)p->gdi_state;
    if (!g || hdc < 0x81000001u || hdc >= 0x81000000u + WW_MAX_DCS) return;
    g->dcs[hdc - 0x81000000u].used = false;
}

static WWGdiDc* get_dc(WWProcess* p, uint32_t hdc) {
    WWGdiState* g = (WWGdiState*)p->gdi_state;
    if (!g || hdc < 0x81000001u || hdc >= 0x81000000u + WW_MAX_DCS) return NULL;
    WWGdiDc* dc = &g->dcs[hdc - 0x81000000u];
    return dc->used ? dc : NULL;
}

static WWGdiFont* get_font(WWProcess* p, uint32_t hfont) {
    WWGdiState* g = (WWGdiState*)p->gdi_state;
    if (!g || hfont < 0x80000001u || hfont >= 0x80000000u + WW_MAX_GDI_OBJS) return &g->fonts[1];
    WWGdiFont* f = &g->fonts[hfont - 0x80000000u];
    return f->used ? f : &g->fonts[1];
}

static int font_scale_for(const WWGdiFont* f) {
    int h = f ? f->height : 14;
    if (h < 0) h = -h;
    int s = (h + 3) / 7;
    return s < 1 ? 1 : (s > 4 ? 4 : s);
}

bool ww_gdi_call(WWProcess* p, const char* dll, const char* sym) {
    if (!dll || (strcasecmp(dll, "GDI32.dll") != 0 && strcasecmp(dll, "GDI32") != 0 &&
                 strcasecmp(dll, "unicows.dll") != 0 && strcasecmp(dll, "unicows") != 0)) {
        return false;
    }
    WWGdiState* g = (WWGdiState*)p->gdi_state;
    CpuContext* c = &p->cpu;

    if (!strcmp(sym, "GetDeviceCaps")) {
        uint32_t idx = arg_u32(c, 1);
        uint32_t val = 0;
        if (idx == 12u) val = 32u;      // BITSPIXEL = 32
        else if (idx == 14u) val = 1u;  // PLANES = 1
        else if (idx == 8u) val = WW_SCREEN_W;
        else if (idx == 10u) val = WW_SCREEN_H;
        else if (idx == 88u || idx == 90u) val = 96u; // LOGPIXELSX/Y
        else if (idx == 116u) val = 60u; // VREFRESH
        ret_stdcall(c, 2, val);
        return true;
    }

    if (!strcmp(sym, "CreateCompatibleDC")) {
        ret_stdcall(c, 1, alloc_dc_slot(p, 0));
        return true;
    }
    if (!strcmp(sym, "DeleteDC")) {
        ww_gdi_free_dc(p, arg_u32(c, 0));
        ret_stdcall(c, 1, 1u);
        return true;
    }
    if (!strcmp(sym, "CreateCompatibleBitmap")) {
        ret_stdcall(c, 3, 0x82000001u);
        return true;
    }
    if (!strcmp(sym, "CreateDIBSection")) {
        uint32_t bmi_va = arg_u32(c, 1);
        uint32_t ppv_bits = arg_u32(c, 3);
        int32_t w = bmi_va ? (int32_t)mem_rd32(c->mem, bmi_va + 4u) : 256;
        int32_t h = bmi_va ? (int32_t)mem_rd32(c->mem, bmi_va + 8u) : 256;
        if (w <= 0) w = 256;
        if (h < 0) h = -h;
        if (h == 0) h = 256;
        uint32_t bits_va = ww_heap_alloc(p, (uint32_t)w * (uint32_t)h * 4u, true);
        if (ppv_bits) mem_wr32(c->mem, ppv_bits, bits_va);
        WWGdiDc* dc = get_dc(p, arg_u32(c, 0));
        if (dc) { dc->width = w; dc->height = h; dc->dib_bits_va = bits_va; }
        ret_stdcall(c, 6, bits_va ? 0x82000002u : 0u);
        return true;
    }
    if (!strcmp(sym, "GetStockObject")) {
        ret_stdcall(c, 1, 0x80000001u);
        return true;
    }
    if (!strcmp(sym, "SelectObject")) {
        WWGdiDc* dc = get_dc(p, arg_u32(c, 0));
        uint32_t obj = arg_u32(c, 1);
        uint32_t prev = dc ? dc->sel_obj : 0x80000001u;
        if (dc && obj >= 0x80000001u && obj < 0x80000000u + WW_MAX_GDI_OBJS) {
            dc->sel_obj = obj;
        }
        ret_stdcall(c, 2, prev);
        return true;
    }
    if (!strcmp(sym, "DeleteObject")) {
        uint32_t obj = arg_u32(c, 0);
        if (obj >= 0x80000002u && obj < 0x80000000u + WW_MAX_GDI_OBJS) {
            g->fonts[obj - 0x80000000u].used = false;
        }
        ret_stdcall(c, 1, 1u);
        return true;
    }
    if (!strcmp(sym, "SetTextColor")) {
        WWGdiDc* dc = get_dc(p, arg_u32(c, 0));
        uint32_t prev = dc ? dc->text_color : 0u;
        if (dc) dc->text_color = arg_u32(c, 1);
        ret_stdcall(c, 2, prev);
        return true;
    }
    if (!strcmp(sym, "SetBkColor")) {
        WWGdiDc* dc = get_dc(p, arg_u32(c, 0));
        uint32_t prev = dc ? dc->bk_color : 0u;
        if (dc) dc->bk_color = arg_u32(c, 1);
        ret_stdcall(c, 2, prev);
        return true;
    }
    if (!strcmp(sym, "SetBkMode")) {
        ret_stdcall(c, 2, 1u); // TRANSPARENT
        return true;
    }
    if (!strcmp(sym, "SetPixelFormat")) { ret_stdcall(c, 3, 1u); return true; }
    if (!strcmp(sym, "ChoosePixelFormat")) { ret_stdcall(c, 2, 1u); return true; }
    if (!strcmp(sym, "GetPixelFormat")) { ret_stdcall(c, 1, 1u); return true; }
    if (!strcmp(sym, "DescribePixelFormat")) {
        uint32_t nbytes = arg_u32(c, 2);
        uint32_t pfd = arg_u32(c, 3);
        if (pfd && nbytes >= 40u) {
            memset(c->mem + pfd, 0, 40);
            mem_wr16(c->mem, pfd + 0u, 40u);        // nSize
            mem_wr16(c->mem, pfd + 2u, 1u);         // nVersion
            mem_wr32(c->mem, pfd + 4u, 0x00000025u);// PFD_DRAW_TO_WINDOW|SUPPORT_OPENGL|DOUBLEBUFFER
            mem_wr8(c->mem,  pfd + 8u, 0u);         // PFD_TYPE_RGBA
            mem_wr8(c->mem,  pfd + 9u, 32u);        // cColorBits
            mem_wr8(c->mem,  pfd + 10u, 8u);        // cRedBits
            mem_wr8(c->mem,  pfd + 12u, 8u);        // cGreenBits
            mem_wr8(c->mem,  pfd + 14u, 8u);        // cBlueBits
            mem_wr8(c->mem,  pfd + 16u, 8u);        // cAlphaBits
            mem_wr8(c->mem,  pfd + 23u, 24u);       // cDepthBits
            mem_wr8(c->mem,  pfd + 24u, 8u);        // cStencilBits
        }
        ret_stdcall(c, 4, 1u);
        return true;
    }
    if (!strcmp(sym, "SwapBuffers")) {
        wwk_gl_present(p);
        ret_stdcall(c, 1, 1u);
        return true;
    }
    if (!strcmp(sym, "GetDeviceGammaRamp")) {
        uint32_t dst = arg_u32(c, 1);
        if (dst && g) memcpy(c->mem + dst, g->gamma_ramp, sizeof(g->gamma_ramp));
        ret_stdcall(c, 2, 1u);
        return true;
    }
    if (!strcmp(sym, "SetDeviceGammaRamp")) {
        uint32_t src = arg_u32(c, 1);
        if (src && g) memcpy(g->gamma_ramp, c->mem + src, sizeof(g->gamma_ramp));
        ret_stdcall(c, 2, 1u);
        return true;
    }
    if (!strcmp(sym, "CreateFontA") || !strcmp(sym, "CreateFontW")) {
        int32_t h = (int32_t)arg_u32(c, 0);
        int32_t weight = (int32_t)arg_u32(c, 4);
        int slot = -1;
        for (int i = 2; i < WW_MAX_GDI_OBJS; i++) {
            if (!g->fonts[i].used) { slot = i; break; }
        }
        if (slot < 0) { ret_stdcall(c, 14, 0x80000001u); return true; }
        WWGdiFont* f = &g->fonts[slot];
        memset(f, 0, sizeof(*f));
        f->used = true;
        f->height = h < 0 ? -h : (h > 0 ? h : 14);
        f->weight = weight;
        if (!strcmp(sym, "CreateFontW")) read_wstr(c, arg_u32(c, 13), f->face, sizeof(f->face));
        else read_cstr(c, arg_u32(c, 13), f->face, sizeof(f->face));
        ret_stdcall(c, 14, 0x80000000u + (uint32_t)slot);
        return true;
    }
    if (!strcmp(sym, "CreateFontIndirectA") || !strcmp(sym, "CreateFontIndirectW")) {
        uint32_t lf_va = arg_u32(c, 0);
        int slot = -1;
        for (int i = 2; i < WW_MAX_GDI_OBJS; i++) {
            if (!g->fonts[i].used) { slot = i; break; }
        }
        if (slot < 0) { ret_stdcall(c, 1, 0x80000001u); return true; }
        WWGdiFont* f = &g->fonts[slot];
        memset(f, 0, sizeof(*f));
        f->used = true;
        int32_t lf_h = lf_va ? (int32_t)mem_rd32(c->mem, lf_va) : 14;
        f->height = lf_h < 0 ? -lf_h : (lf_h > 0 ? lf_h : 14);
        f->weight = lf_va ? (int)mem_rd32(c->mem, lf_va + 16u) : 400;
        if (lf_va) {
            if (!strcmp(sym, "CreateFontIndirectW")) read_wstr(c, lf_va + 28u, f->face, sizeof(f->face));
            else read_cstr(c, lf_va + 28u, f->face, sizeof(f->face));
        }
        ret_stdcall(c, 1, 0x80000000u + (uint32_t)slot);
        return true;
    }
    if (!strcmp(sym, "GetTextMetricsA") || !strcmp(sym, "GetTextMetricsW")) {
        bool wide = !strcmp(sym, "GetTextMetricsW");
        WWGdiDc* dc = get_dc(p, arg_u32(c, 0));
        uint32_t tm_va = arg_u32(c, 1);
        const WWGdiFont* f = get_font(p, dc ? dc->sel_obj : 0x80000001u);
        int h = f ? f->height : 14;
        if (h < 8) h = 14;
        int asc = (h * 4) / 5;
        int desc = h - asc;
        if (tm_va) {
            memset(c->mem + tm_va, 0, wide ? 60u : 56u);
            mem_wr32(c->mem, tm_va + 0u, (uint32_t)h);        // tmHeight
            mem_wr32(c->mem, tm_va + 4u, (uint32_t)asc);      // tmAscent
            mem_wr32(c->mem, tm_va + 8u, (uint32_t)desc);     // tmDescent
            mem_wr32(c->mem, tm_va + 20u, (uint32_t)(h / 2)); // tmAveCharWidth
            mem_wr32(c->mem, tm_va + 24u, (uint32_t)h);       // tmMaxCharWidth
            mem_wr32(c->mem, tm_va + 28u, (uint32_t)(f ? f->weight : 400));
            if (wide) {
                mem_wr16(c->mem, tm_va + 44u, 0x0020u);       // tmFirstChar (WCHAR)
                mem_wr16(c->mem, tm_va + 46u, 0x00FFu);       // tmLastChar  (WCHAR)
                mem_wr16(c->mem, tm_va + 48u, (uint16_t)'?'); // tmDefaultChar
                mem_wr16(c->mem, tm_va + 50u, (uint16_t)' '); // tmBreakChar
            } else {
                mem_wr8(c->mem, tm_va + 44u, 0x20u);          // tmFirstChar (BYTE)
                mem_wr8(c->mem, tm_va + 45u, 0xFFu);          // tmLastChar  (BYTE)
                mem_wr8(c->mem, tm_va + 46u, (uint8_t)'?');   // tmDefaultChar
                mem_wr8(c->mem, tm_va + 47u, (uint8_t)' ');   // tmBreakChar
            }
        }
        ret_stdcall(c, 2, 1u);
        return true;
    }
    if (!strcmp(sym, "GetTextExtentPoint32A") || !strcmp(sym, "GetTextExtentPoint32W")) {
        bool wide = !strcmp(sym, "GetTextExtentPoint32W");
        WWGdiDc* dc = get_dc(p, arg_u32(c, 0));
        uint32_t str_va = arg_u32(c, 1);
        int32_t count = (int32_t)arg_u32(c, 2);
        uint32_t sz_va = arg_u32(c, 3);
        const WWGdiFont* f = get_font(p, dc ? dc->sel_obj : 0x80000001u);
        int h = (f && f->height >= 8) ? f->height : 14;
        if (count < 0) count = 0;
        int total_w = 0;
        int space_w = (h * 3 + 5) / 10;
        if (space_w < 4) space_w = 4;
        int glyph_w = (h + 1) / 2;
        if (glyph_w < 5) glyph_w = 5;
        for (int32_t i = 0; i < count; i++) {
            uint32_t ch = 0x41u;
            if (str_va) {
                ch = wide ? mem_rd16(c->mem, str_va + (uint32_t)i * 2u)
                          : mem_rd8(c->mem, str_va + (uint32_t)i);
            }
            total_w += (ch == 0x20u || ch == 0xA0u) ? space_w : glyph_w;
        }
        if (sz_va) {
            mem_wr32(c->mem, sz_va, (uint32_t)total_w);
            mem_wr32(c->mem, sz_va + 4u, (uint32_t)h);
        }
        ret_stdcall(c, 4, 1u);
        return true;
    }
    if (!strcmp(sym, "TextOutA") || !strcmp(sym, "TextOutW")) {
        bool wide = !strcmp(sym, "TextOutW");
        uint32_t hdc = arg_u32(c, 0);
        int32_t x = (int32_t)arg_u32(c, 1);
        int32_t y = (int32_t)arg_u32(c, 2);
        uint32_t str_va = arg_u32(c, 3);
        int32_t count = (int32_t)arg_u32(c, 4);
        WWGdiDc* dc = get_dc(p, hdc);
        if (dc && dc->dib_bits_va && str_va && count > 0 && dc->width > 0 && dc->height > 0) {
            const WWGdiFont* f = get_font(p, dc->sel_obj);
            int sc = font_scale_for(f);
            uint32_t fg = (dc->text_color & 0x00FFFFFFu) | 0xFF000000u;
            int cx = x;
            for (int i = 0; i < count; i++) {
                uint16_t ch = wide ? mem_rd16(c->mem, str_va + (uint32_t)i * 2u)
                                   : mem_rd8(c->mem, str_va + (uint32_t)i);
                if (ch < 32 || ch > 126) ch = ' ';
                const uint8_t* glyph = k_font5x7[ch - 32];
                for (int col = 0; col < 5; col++) {
                    uint8_t bits = glyph[col];
                    for (int row = 0; row < 7; row++) {
                        if (!(bits & (1u << row))) continue;
                        for (int dy = 0; dy < sc; dy++) {
                            int py = y + row * sc + dy;
                            if (py < 0 || py >= dc->height) continue;
                            for (int dx = 0; dx < sc; dx++) {
                                int px = cx + col * sc + dx;
                                if (px >= 0 && px < dc->width) {
                                    mem_wr32(c->mem, dc->dib_bits_va + ((uint32_t)(py * dc->width + px) * 4u), fg);
                                }
                            }
                        }
                    }
                }
                cx += 6 * sc;
            }
        }
        ret_stdcall(c, 5, 1u);
        return true;
    }
    if (!strcmp(sym, "GetGlyphOutlineW") || !strcmp(sym, "GetGlyphOutlineA")) {
        WWGdiDc* dc = get_dc(p, arg_u32(c, 0));
        uint32_t uChar = arg_u32(c, 1);
        uint32_t uFormat = arg_u32(c, 2);
        uint32_t lpgm = arg_u32(c, 3);
        uint32_t cjBuf = arg_u32(c, 4);
        uint32_t pvBuf = arg_u32(c, 5);
        // On Windows, space (0x20) has no outline bitmap; returning GDI_ERROR lets Torque
        // fall through to GetTextExtentPoint32W for proportional space advance with zero bitmap.
        if (uChar == 0x20u || uChar == 0xA0u) {
            ret_stdcall(c, 7, 0xFFFFFFFFu);
            return true;
        }
        const WWGdiFont* f = get_font(p, dc ? dc->sel_obj : 0x80000001u);
        int sc = font_scale_for(f);
        uint32_t bw = (uint32_t)(5 * sc);
        uint32_t bh = (uint32_t)(7 * sc);
        if (lpgm) {
            mem_wr32(c->mem, lpgm + 0u, bw);                   // gmBlackBoxX
            mem_wr32(c->mem, lpgm + 4u, bh);                   // gmBlackBoxY
            mem_wr32(c->mem, lpgm + 8u, 0u);                   // gmptGlyphOrigin.x
            mem_wr32(c->mem, lpgm + 12u, bh);                  // gmptGlyphOrigin.y
            mem_wr16(c->mem, lpgm + 16u, (uint16_t)(6 * sc));  // gmCellIncX
            mem_wr16(c->mem, lpgm + 18u, 0u);                  // gmCellIncY
        }
        if ((uFormat & 0x0Fu) == 0u) { // GGO_METRICS
            ret_stdcall(c, 7, 0u);
            return true;
        }
        bool is_1bit = ((uFormat & 0x0Fu) == 1u); // GGO_BITMAP
        uint32_t stride = is_1bit ? (((bw + 31u) / 32u) * 4u) : ((bw + 3u) & ~3u);
        uint32_t need = stride * bh;
        if (!pvBuf || cjBuf == 0u) {
            ret_stdcall(c, 7, need);
            return true;
        }
        if (cjBuf < need) {
            ret_stdcall(c, 7, 0xFFFFFFFFu); // GDI_ERROR
            return true;
        }
        memset(c->mem + pvBuf, 0, need);
        if (uChar >= 32u && uChar <= 126u) {
            const uint8_t* glyph = k_font5x7[uChar - 32u];
            uint8_t on_val = 64u; // GGO_GRAY8_BITMAP max (0..64)
            if ((uFormat & 0x0Fu) == 4u) on_val = 4u;       // GGO_GRAY2_BITMAP
            else if ((uFormat & 0x0Fu) == 5u) on_val = 16u; // GGO_GRAY4_BITMAP
            for (int col = 0; col < 5; col++) {
                uint8_t bits = glyph[col];
                for (int row = 0; row < 7; row++) {
                    if (!(bits & (1u << row))) continue;
                    for (int dy = 0; dy < sc; dy++) {
                        uint32_t py = (uint32_t)(row * sc + dy);
                        for (int dx = 0; dx < sc; dx++) {
                            uint32_t px = (uint32_t)(col * sc + dx);
                            if (is_1bit) {
                                uint32_t off = py * stride + (px >> 3);
                                uint8_t b = mem_rd8(c->mem, pvBuf + off) | (uint8_t)(0x80u >> (px & 7u));
                                mem_wr8(c->mem, pvBuf + off, b);
                            } else {
                                mem_wr8(c->mem, pvBuf + py * stride + px, on_val);
                            }
                        }
                    }
                }
            }
        }
        ret_stdcall(c, 7, need);
        return true;
    }

    if (!strcmp(sym, "EnumFontFamiliesExA") || !strcmp(sym, "EnumFontFamiliesExW")) {
        ret_stdcall(c, 5, 1u);
        return true;
    }

    return false;
}
