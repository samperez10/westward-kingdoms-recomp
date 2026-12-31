/* Extended Win32, WINMM, IMM32, ADVAPI32, and offline WSOCK32 entry points
 * imported statically or probed dynamically by Westward Kingdoms (Torque Engine).
 *
 * Canonical KERNEL32/unicows A/W string, locale, file, and TLS/FLS handlers
 * live in wwk_win32_core.c so there are zero duplicate divergent arities.
 */
#define _GNU_SOURCE
#include "wwk_host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

static uint32_t copy_path(CpuContext* c, uint32_t va, uint32_t cap, const char* s) {
    const size_t len = strlen(s) + 1;
    if (!va || cap < len) return (uint32_t)len;
    memcpy(c->mem + va, s, len);
    return (uint32_t)(len - 1);
}

static uint32_t bswap32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0x0000FF00u) | ((v << 8) & 0x00FF0000u) | (v << 24);
}

static uint64_t sys_time_to_ft(CpuContext* c, uint32_t va) {
    uint16_t y  = mem_rd16(c->mem, va + 0);
    uint16_t mo = mem_rd16(c->mem, va + 2);
    uint16_t d  = mem_rd16(c->mem, va + 6);
    uint16_t h  = mem_rd16(c->mem, va + 8);
    uint16_t mi = mem_rd16(c->mem, va + 10);
    uint16_t s  = mem_rd16(c->mem, va + 12);
    uint16_t ms = mem_rd16(c->mem, va + 14);
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = (int)y - 1900;
    tmv.tm_mon  = (int)mo - 1;
    tmv.tm_mday = (int)d;
    tmv.tm_hour = (int)h;
    tmv.tm_min  = (int)mi;
    tmv.tm_sec  = (int)s;
    time_t t = timegm(&tmv);
    uint64_t secs = (uint64_t)(t + 11644473600LL);
    return secs * 10000000ull + (uint64_t)ms * 10000ull;
}

bool wwk_win32_ext_call(WWProcess* p, const char* sym) {
    CpuContext* c = &p->cpu;

    /* ---- paths, drives, locale ------------------------------------- */
    if (!strcmp(sym, "GetSystemDirectoryA")) {
        ret_stdcall(c, 2, copy_path(c, arg_u32(c, 0), arg_u32(c, 1), "C:\\WINDOWS\\SYSTEM32"));
        return true;
    }
    if (!strcmp(sym, "GetWindowsDirectoryA")) {
        ret_stdcall(c, 2, copy_path(c, arg_u32(c, 0), arg_u32(c, 1), "C:\\WINDOWS"));
        return true;
    }
    if (!strcmp(sym, "GetDriveTypeA") || !strcmp(sym, "GetDriveTypeW")) {
        ret_stdcall(c, 1, 3u); // DRIVE_FIXED
        return true;
    }
    if (!strcmp(sym, "GetLogicalDriveStringsA")) {
        /* Double-null-terminated list: "C:\\\0\0" (5 bytes total).
         * Windows contract: if cap < 5 (or buf==NULL), return required size (5).
         * On success, write all 5 bytes and return 4 (chars excluding final NUL). */
        const uint32_t cap = arg_u32(c, 0), buf = arg_u32(c, 1);
        if (!buf || cap < 5u) { ret_stdcall(c, 2, 5u); return true; }
        mem_wr8(c->mem, buf + 0u, 'C');
        mem_wr8(c->mem, buf + 1u, ':');
        mem_wr8(c->mem, buf + 2u, '\\');
        mem_wr8(c->mem, buf + 3u, '\0');
        mem_wr8(c->mem, buf + 4u, '\0');
        ret_stdcall(c, 2, 4u);
        return true;
    }
    if (!strcmp(sym, "GetLogicalDriveStringsW")) {
        const uint32_t cap = arg_u32(c, 0), buf = arg_u32(c, 1);
        if (!buf || cap < 5u) { ret_stdcall(c, 2, 5u); return true; }
        mem_wr16(c->mem, buf + 0u, 'C');
        mem_wr16(c->mem, buf + 2u, ':');
        mem_wr16(c->mem, buf + 4u, '\\');
        mem_wr16(c->mem, buf + 6u, 0u);
        mem_wr16(c->mem, buf + 8u, 0u);
        ret_stdcall(c, 2, 4u);
        return true;
    }
    if (!strcmp(sym, "GetLogicalDrives")) { ret_stdcall(c, 0, 0x4u); return true; } // C:
    if (!strcmp(sym, "GetVolumeInformationA") || !strcmp(sym, "GetVolumeInformationW")) {
        ret_stdcall(c, 8, 0u);
        return true;
    }
    if (!strcmp(sym, "SetVolumeLabelA") || !strcmp(sym, "SetVolumeLabelW")) {
        ret_stdcall(c, 2, 0u);
        return true;
    }
    if (!strcmp(sym, "EnumSystemLocalesA")) { ret_stdcall(c, 2, 1u); return true; }
    if (!strcmp(sym, "IsValidLocale")) { ret_stdcall(c, 2, 1u); return true; }
    if (!strcmp(sym, "GetUserDefaultLCID")) { ret_stdcall(c, 0, 0x0409u); return true; }
    if (!strcmp(sym, "ToAscii") || !strcmp(sym, "ToUnicode")) {
        bool is_uni = (sym[2] == 'U');
        uint32_t vk = arg_u32(c, 0);
        uint32_t ks_va = arg_u32(c, 2);
        uint32_t out_va = arg_u32(c, 3);
        int32_t cap = is_uni ? (int32_t)arg_u32(c, 4) : 1;
        bool shifted = false, ctrl = false, alt = false;
        if (ks_va && wwk_hooks_va_readable(p, ks_va, 256u)) {
            shifted = ((mem_rd8(c->mem, ks_va + 0x10u) |
                        mem_rd8(c->mem, ks_va + 0xA0u) |
                        mem_rd8(c->mem, ks_va + 0xA1u)) & 0x80u) != 0u;
            ctrl    = ((mem_rd8(c->mem, ks_va + 0x11u) |
                        mem_rd8(c->mem, ks_va + 0xA2u) |
                        mem_rd8(c->mem, ks_va + 0xA3u)) & 0x80u) != 0u;
            alt     = ((mem_rd8(c->mem, ks_va + 0x12u) |
                        mem_rd8(c->mem, ks_va + 0xA4u) |
                        mem_rd8(c->mem, ks_va + 0xA5u)) & 0x80u) != 0u;
        } else {
            shifted = p->shift_down;
            ctrl    = p->ctrl_down;
            alt     = p->alt_down;
        }
        uint16_t ch = 0;
        if (!ctrl && !alt) {
            static const char kDigitShift[10] = { ')', '!', '@', '#', '$', '%', '^', '&', '*', '(' };
            if (vk >= 'A' && vk <= 'Z') {
                ch = shifted ? (uint16_t)vk : (uint16_t)(vk + ('a' - 'A'));
            } else if (vk >= '0' && vk <= '9') {
                ch = shifted ? (uint16_t)kDigitShift[vk - '0'] : (uint16_t)vk;
            } else {
                switch (vk) {
                    case 0x20u: ch = ' '; break;
                    case 0xBAu: ch = shifted ? ':' : ';'; break;
                    case 0xBBu: ch = shifted ? '+' : '='; break;
                    case 0xBCu: ch = shifted ? '<' : ','; break;
                    case 0xBDu: ch = shifted ? '_' : '-'; break;
                    case 0xBEu: ch = shifted ? '>' : '.'; break;
                    case 0xBFu: ch = shifted ? '?' : '/'; break;
                    case 0xC0u: ch = shifted ? '~' : '`'; break;
                    case 0xDBu: ch = shifted ? '{' : '['; break;
                    case 0xDCu: ch = shifted ? '|' : '\\'; break;
                    case 0xDDu: ch = shifted ? '}' : ']'; break;
                    case 0xDEu: ch = shifted ? '"' : '\''; break;
                    case 0xE2u: ch = shifted ? '>' : '<'; break;
                    default: break;
                }
            }
        }
        uint32_t ret = 0;
        if (ch && out_va && cap >= 1 && wwk_hooks_va_readable(p, out_va, 2u)) {
            mem_wr16(c->mem, out_va, ch);
            ret = 1u;
        } else if (out_va && !is_uni && wwk_hooks_va_readable(p, out_va, 2u)) {
            mem_wr16(c->mem, out_va, 0u);
        }
        ret_stdcall(c, is_uni ? 6u : 5u, ret);
        return true;
    }

    /* ---- files and timestamps -------------------------------------- */
    if (!strcmp(sym, "GetFileSize")) {
        uint32_t h = arg_u32(c, 0), high_va = arg_u32(c, 1);
        WWFileHandle* fh = get_file(p, h);
        uint32_t size = 0xFFFFFFFFu, high = 0;
        if (fh && fh->fp) {
            long cur = ftell(fh->fp);
            if (fseek(fh->fp, 0, SEEK_END) == 0) {
                long end = ftell(fh->fp);
                if (end >= 0) {
                    size = (uint32_t)end;
                    high = (uint32_t)((uint64_t)end >> 32);
                }
            }
            fseek(fh->fp, cur, SEEK_SET);
        }
        if (high_va) mem_wr32(c->mem, high_va, high);
        ret_stdcall(c, 2, size);
        return true;
    }
    if (!strcmp(sym, "SetFileTime")) { ret_stdcall(c, 4, 1u); return true; }
    if (!strcmp(sym, "SystemTimeToFileTime")) {
        uint64_t ft = sys_time_to_ft(c, arg_u32(c, 0));
        mem_wr64(c->mem, arg_u32(c, 1), ft);
        ret_stdcall(c, 2, 1u);
        return true;
    }
    if (!strcmp(sym, "LocalFileTimeToFileTime")) {
        mem_wr64(c->mem, arg_u32(c, 1), mem_rd64(c->mem, arg_u32(c, 0)));
        ret_stdcall(c, 2, 1u);
        return true;
    }
    if (!strcmp(sym, "GetFileAttributesExA") || !strcmp(sym, "GetFileAttributesExW")) {
        char path[512];
        if (!strcmp(sym, "GetFileAttributesExW")) read_wstr(c, arg_u32(c, 0), path, sizeof(path));
        else read_cstr(c, arg_u32(c, 0), path, sizeof(path));
        bool is_dir = false;
        const bool exists = path[0] && ww_vfs_exists(p, path, &is_dir);
        const uint32_t info = arg_u32(c, 2);
        if (exists && info) {
            mem_wr32(c->mem, info + 0x00, is_dir ? 0x10u : 0x80u);
            mem_wr64(c->mem, info + 0x04, 0);
            mem_wr64(c->mem, info + 0x0C, 0);
            mem_wr64(c->mem, info + 0x14, 0);
            mem_wr32(c->mem, info + 0x1C, 0);
            mem_wr32(c->mem, info + 0x20, 0);
        }
        ret_stdcall(c, 3, exists ? 1u : 0u);
        return true;
    }

    /* ---- window plumbing ------------------------------------------- */
    if (!strcmp(sym, "AdjustWindowRect")) { ret_stdcall(c, 3, 1u); return true; }
    if (!strcmp(sym, "AdjustWindowRectEx")) { ret_stdcall(c, 4, 1u); return true; }
    if (!strcmp(sym, "MapWindowPoints")) { ret_stdcall(c, 4, 1u); return true; }
    if (!strcmp(sym, "ClipCursor")) { ret_stdcall(c, 1, 1u); return true; }
    if (!strcmp(sym, "SetCursorPos")) {
        p->mouse_x = (int32_t)arg_u32(c, 0);
        p->mouse_y = (int32_t)arg_u32(c, 1);
        ret_stdcall(c, 2, 1u);
        return true;
    }
    if (!strcmp(sym, "GetDesktopWindow")) { ret_stdcall(c, 0, 0x00010001u); return true; }
    if (!strcmp(sym, "GetForegroundWindow")) { ret_stdcall(c, 0, p->main_hwnd); return true; }
    if (!strcmp(sym, "GetWindowThreadProcessId")) {
        uint32_t out = arg_u32(c, 1);
        if (out) mem_wr32(c->mem, out, 0x1000u);
        ret_stdcall(c, 2, 0x1004u);
        return true;
    }
    if (!strcmp(sym, "SetTimer")) {
        uint32_t id = arg_u32(c, 1);
        ret_stdcall(c, 4, id ? id : 0x1001u);
        return true;
    }
    if (!strcmp(sym, "KillTimer")) { ret_stdcall(c, 2, 1u); return true; }
    if (!strcmp(sym, "ChangeDisplaySettingsA") || !strcmp(sym, "ChangeDisplaySettingsW")) {
        ret_stdcall(c, 2, 0u); // DISP_CHANGE_SUCCESSFUL
        return true;
    }
    if (!strcmp(sym, "EnumDisplaySettingsA") || !strcmp(sym, "EnumDisplaySettingsW")) {
        bool wide = !strcmp(sym, "EnumDisplaySettingsW");
        uint32_t mode = arg_u32(c, 1);
        uint32_t dm = arg_u32(c, 2);
        static const struct { uint32_t w, h, bpp; } kModes[] = {
            { 800u,  600u, 32u },
            { 1024u, 768u, 32u },
            { 1280u, 768u, 32u },
            { 1366u, 768u, 32u },
            { 800u,  600u, 16u },
            { 1024u, 768u, 16u },
            { 1280u, 768u, 16u },
            { 1366u, 768u, 16u },
        };
        uint32_t idx = 0;
        if (mode == 0xFFFFFFFFu || mode == 0xFFFFFFFEu) {
            idx = 1; // ENUM_CURRENT_SETTINGS / ENUM_REGISTRY_SETTINGS -> 1024x768x32
        } else if (mode < (sizeof(kModes) / sizeof(kModes[0]))) {
            idx = mode;
        } else {
            ret_stdcall(c, 3, 0u);
            return true;
        }
        if (dm) {
            if (wide) {
                memset(c->mem + dm, 0, 220);
                mem_wr16(c->mem, dm + 68u, 220u);              // dmSize (DEVMODEW)
                mem_wr32(c->mem, dm + 72u, 0x005C0000u);       // dmFields
                mem_wr32(c->mem, dm + 168u, kModes[idx].bpp);  // dmBitsPerPel
                mem_wr32(c->mem, dm + 172u, kModes[idx].w);    // dmPelsWidth
                mem_wr32(c->mem, dm + 176u, kModes[idx].h);    // dmPelsHeight
                mem_wr32(c->mem, dm + 184u, 60u);              // dmDisplayFrequency
            } else {
                memset(c->mem + dm, 0, 156);
                mem_wr16(c->mem, dm + 36u, 156u);              // dmSize (DEVMODEA)
                mem_wr32(c->mem, dm + 40u, 0x005C0000u);       // dmFields
                mem_wr32(c->mem, dm + 104u, kModes[idx].bpp);  // dmBitsPerPel
                mem_wr32(c->mem, dm + 108u, kModes[idx].w);    // dmPelsWidth
                mem_wr32(c->mem, dm + 112u, kModes[idx].h);    // dmPelsHeight
                mem_wr32(c->mem, dm + 120u, 60u);              // dmDisplayFrequency
            }
        }
        ret_stdcall(c, 3, 1u);
        return true;
    }

    /* ---- clipboard & misc USER32 ------------------------------------ */
    if (!strcmp(sym, "OpenClipboard")) { ret_stdcall(c, 1, 1u); return true; }
    if (!strcmp(sym, "CloseClipboard")) { ret_stdcall(c, 0, 1u); return true; }
    if (!strcmp(sym, "EmptyClipboard")) { ret_stdcall(c, 0, 1u); return true; }
    if (!strcmp(sym, "SetClipboardData")) { ret_stdcall(c, 2, arg_u32(c, 1)); return true; }
    if (!strcmp(sym, "GetClipboardData")) { ret_stdcall(c, 1, 0u); return true; }
    if (!strcmp(sym, "IsClipboardFormatAvailable")) { ret_stdcall(c, 1, 0u); return true; }
    if (!strcmp(sym, "SetWindowTextA") || !strcmp(sym, "SetWindowTextW")) { ret_stdcall(c, 2, 1u); return true; }
    if (!strcmp(sym, "SystemParametersInfoA") || !strcmp(sym, "SystemParametersInfoW")) { ret_stdcall(c, 4, 1u); return true; }
    if (!strcmp(sym, "MapVirtualKeyA") || !strcmp(sym, "MapVirtualKeyW")) {
        /* Standard US-QWERTY AT Set-1 scancode <-> Win32 VK table so Torque's
         * WinInput::buildCharMap (sub_5f8fd0) properly populates gAsciiTable
         * (Torque VK table) and binds 'r', 'b', 'w/a/s/d', digits, and symbols! */
        static const uint8_t kVscToVk[0x59] = {
            /* 0x00 */ 0x00, 0x1B, '1',  '2',  '3',  '4',  '5',  '6',
            /* 0x08 */ '7',  '8',  '9',  '0',  0xBD, 0xBB, 0x08, 0x09,
            /* 0x10 */ 'Q',  'W',  'E',  'R',  'T',  'Y',  'U',  'I',
            /* 0x18 */ 'O',  'P',  0xDB, 0xDD, 0x0D, 0x11, 'A',  'S',
            /* 0x20 */ 'D',  'F',  'G',  'H',  'J',  'K',  'L',  0xBA,
            /* 0x28 */ 0xDE, 0xC0, 0x10, 0xDC, 'Z',  'X',  'C',  'V',
            /* 0x30 */ 'B',  'N',  'M',  0xBC, 0xBE, 0xBF, 0x10, 0x6A,
            /* 0x38 */ 0x12, 0x20, 0x14, 0x70, 0x71, 0x72, 0x73, 0x74,
            /* 0x40 */ 0x75, 0x76, 0x77, 0x78, 0x79, 0x90, 0x91, 0x67,
            /* 0x48 */ 0x68, 0x69, 0x6D, 0x64, 0x65, 0x66, 0x6B, 0x61,
            /* 0x50 */ 0x62, 0x63, 0x60, 0x6E, 0x00, 0x00, 0xE2, 0x7A,
            /* 0x58 */ 0x7B
        };
        uint32_t code = arg_u32(c, 0), type = arg_u32(c, 1);
        uint32_t out = 0;
        if (type == 0u) { // MAPVK_VK_TO_VSC
            uint32_t vk = code;
            if (vk == 0xA0u) out = 0x2Au;      // VK_LSHIFT
            else if (vk == 0xA1u) out = 0x36u; // VK_RSHIFT
            else if (vk == 0xA2u || vk == 0xA3u) out = 0x1Du;
            else if (vk == 0xA4u || vk == 0xA5u) out = 0x38u;
            else {
                for (uint32_t sc = 1u; sc < (uint32_t)sizeof(kVscToVk); sc++) {
                    if (kVscToVk[sc] == vk) { out = sc; break; }
                }
            }
        } else if (type == 1u || type == 3u) { // MAPVK_VSC_TO_VK / MAPVK_VSC_TO_VK_EX
            uint32_t sc = code & 0xFFu;
            if (type == 3u && sc == 0x2Au) out = 0xA0u;
            else if (type == 3u && sc == 0x36u) out = 0xA1u;
            else if (type == 3u && sc == 0x1Du) out = 0xA2u;
            else if (type == 3u && sc == 0x38u) out = 0xA4u;
            else if (sc < (uint32_t)sizeof(kVscToVk)) out = kVscToVk[sc];
        } else if (type == 2u) { // MAPVK_VK_TO_CHAR
            if ((code >= 'A' && code <= 'Z') || (code >= '0' && code <= '9') || code == ' ') {
                out = code;
            } else {
                switch (code) {
                    case 0xBAu: out = ';'; break;
                    case 0xBBu: out = '='; break;
                    case 0xBCu: out = ','; break;
                    case 0xBDu: out = '-'; break;
                    case 0xBEu: out = '.'; break;
                    case 0xBFu: out = '/'; break;
                    case 0xC0u: out = '`'; break;
                    case 0xDBu: out = '['; break;
                    case 0xDCu: out = '\\'; break;
                    case 0xDDu: out = ']'; break;
                    case 0xDEu: out = '\''; break;
                    case 0xE2u: out = '\\'; break;
                    default: break;
                }
            }
        }
        ret_stdcall(c, 2, out);
        return true;
    }
    if (!strcmp(sym, "GlobalAlloc")) { ret_stdcall(c, 2, ww_heap_alloc(p, arg_u32(c, 1), true)); return true; }
    if (!strcmp(sym, "GlobalFree")) { ww_heap_free(p, arg_u32(c, 0)); ret_stdcall(c, 1, 0u); return true; }
    if (!strcmp(sym, "GlobalLock")) { ret_stdcall(c, 1, arg_u32(c, 0)); return true; }
    if (!strcmp(sym, "GlobalUnlock")) { ret_stdcall(c, 1, 0u); return true; }

    /* ---- IMM32 ------------------------------------------------------ */
    if (!strcmp(sym, "ImmGetContext")) { ret_stdcall(c, 1, 0u); return true; }
    if (!strcmp(sym, "ImmReleaseContext")) { ret_stdcall(c, 2, 1u); return true; }
    if (!strcmp(sym, "ImmAssociateContext")) { ret_stdcall(c, 2, 0u); return true; }

    /* ---- console, debug, registry, system misc ---------------------- */
    if (!strcmp(sym, "AllocConsole")) { ret_stdcall(c, 0, 1u); return true; }
    if (!strcmp(sym, "FreeConsole")) { ret_stdcall(c, 0, 1u); return true; }
    if (!strcmp(sym, "SetConsoleTitleA") || !strcmp(sym, "SetConsoleTitleW")) { ret_stdcall(c, 1, 1u); return true; }
    if (!strcmp(sym, "ReadConsoleInputA") || !strcmp(sym, "ReadConsoleInputW")) {
        uint32_t out = arg_u32(c, 3);
        if (out) mem_wr32(c->mem, out, 0u);
        ret_stdcall(c, 4, 1u);
        return true;
    }
    if (!strcmp(sym, "CreateSemaphoreA") || !strcmp(sym, "CreateSemaphoreW")) {
        int32_t init_c = (int32_t)arg_u32(c, 1);
        int32_t max_c = (int32_t)arg_u32(c, 2);
        int slot = -1;
        for (int i = 1; i < WW_MAX_EVENTS; i++) {
            if (!p->events[i].used) { slot = i; break; }
        }
        if (slot < 0) { ret_stdcall(c, 4, 0u); return true; }
        memset(&p->events[slot], 0, sizeof(WWEventObj));
        p->events[slot].used = true;
        p->events[slot].is_semaphore = true;
        p->events[slot].sem_count = init_c;
        p->events[slot].sem_max = max_c > 0 ? max_c : 1;
        ret_stdcall(c, 4, 0x00060000u + (uint32_t)slot);
        return true;
    }
    if (!strcmp(sym, "CreateMutexA") || !strcmp(sym, "CreateMutexW")) {
        c->last_error = 0u;
        ret_stdcall(c, 3, 0x00069001u);
        return true;
    }
    if (!strcmp(sym, "CreateProcessA") || !strcmp(sym, "CreateProcessW")) {
        ret_stdcall(c, 10, 0u);
        return true;
    }
    if (!strcmp(sym, "DebugBreak")) { ret_stdcall(c, 0, 0u); return true; }
    if (!strcmp(sym, "GetNumberOfConsoleInputEvents")) {
        uint32_t out = arg_u32(c, 1);
        if (out) mem_wr32(c->mem, out, 0u);
        ret_stdcall(c, 2, 1u);
        return true;
    }
    if (!strcmp(sym, "FreeLibrary")) { ret_stdcall(c, 1, 1u); return true; }
    if (!strcmp(sym, "ReleaseSemaphore")) {
        uint32_t h = arg_u32(c, 0);
        int32_t rel = (int32_t)arg_u32(c, 1);
        uint32_t out = arg_u32(c, 2);
        int32_t prev = 0;
        if (h > 0x00060000u && h < 0x00060000u + WW_MAX_EVENTS) {
            WWEventObj* ev = &p->events[h - 0x00060000u];
            if (ev->used && ev->is_semaphore) {
                prev = ev->sem_count;
                ev->sem_count += rel;
                if (ev->sem_count > ev->sem_max) ev->sem_count = ev->sem_max;
            }
        }
        if (out) mem_wr32(c->mem, out, (uint32_t)prev);
        ret_stdcall(c, 3, 1u);
        return true;
    }
    if (!strcmp(sym, "SetProcessAffinityMask")) { ret_stdcall(c, 2, 1u); return true; }
    if (!strcmp(sym, "RegCloseKey")) { ret_stdcall(c, 1, 0u); return true; }
    if (!strcmp(sym, "RegCreateKeyExA") || !strcmp(sym, "RegCreateKeyExW")) {
        uint32_t phk = arg_u32(c, 7), pdisp = arg_u32(c, 8);
        if (phk) mem_wr32(c->mem, phk, 0x00071001u);
        if (pdisp) mem_wr32(c->mem, pdisp, 1u); // REG_CREATED_NEW_KEY
        ret_stdcall(c, 9, 0u); // ERROR_SUCCESS
        return true;
    }
    if (!strcmp(sym, "RegSetValueExA") || !strcmp(sym, "RegSetValueExW")) { ret_stdcall(c, 6, 0u); return true; }
    if (!strcmp(sym, "RegOpenKeyExA") || !strcmp(sym, "RegOpenKeyExW")) { ret_stdcall(c, 5, 2u); return true; }
    if (!strcmp(sym, "RegQueryValueExA") || !strcmp(sym, "RegQueryValueExW")) { ret_stdcall(c, 6, 2u); return true; }
    if (!strcmp(sym, "GetVersion")) { ret_stdcall(c, 0, 0x0A280105u); return true; }
    if (!strcmp(sym, "GlobalMemoryStatus")) {
        uint32_t st = arg_u32(c, 0);
        if (st) {
            mem_wr32(c->mem, st + 0x00, 32u);
            mem_wr32(c->mem, st + 0x04, 30u);
            mem_wr32(c->mem, st + 0x08, 512u << 20);
            mem_wr32(c->mem, st + 0x0C, 256u << 20);
            mem_wr32(c->mem, st + 0x10, 1024u << 20);
            mem_wr32(c->mem, st + 0x14, 512u << 20);
            mem_wr32(c->mem, st + 0x18, 0x7FFFFFFFu);
            mem_wr32(c->mem, st + 0x1C, 0x7FFFFFFFu);
        }
        ret_stdcall(c, 1, 0u);
        return true;
    }
    if (!strcmp(sym, "GetDiskFreeSpaceA")) {
        const uint32_t spc = arg_u32(c, 1), bps = arg_u32(c, 2);
        const uint32_t freec = arg_u32(c, 3), totalc = arg_u32(c, 4);
        if (spc) mem_wr32(c->mem, spc, 64u);
        if (bps) mem_wr32(c->mem, bps, 512u);
        if (freec) mem_wr32(c->mem, freec, 2000000u);
        if (totalc) mem_wr32(c->mem, totalc, 4000000u);
        ret_stdcall(c, 5, 1u);
        return true;
    }

    /* ---- WINMM (timer + no CD/mixer drivers; audio is OpenAL) ------- */
    if (!strcmp(sym, "timeGetTime")) { ret_stdcall(c, 0, ww_now_ms(p)); return true; }
    if (!strcmp(sym, "timeBeginPeriod") || !strcmp(sym, "timeEndPeriod")) { ret_stdcall(c, 1, 0u); return true; }
    if (!strcmp(sym, "timeGetDevCaps")) {
        uint32_t tc = arg_u32(c, 0);
        if (tc) { mem_wr32(c->mem, tc + 0u, 1u); mem_wr32(c->mem, tc + 4u, 1000u); }
        ret_stdcall(c, 2, 0u);
        return true;
    }
    if (!strcmp(sym, "timeSetEvent")) { ret_stdcall(c, 5, 0u); return true; }
    if (!strcmp(sym, "timeKillEvent")) { ret_stdcall(c, 1, 0u); return true; }
    if (!strcmp(sym, "auxGetNumDevs")) { ret_stdcall(c, 0, 0u); return true; }
    if (!strcmp(sym, "auxGetDevCapsA") || !strcmp(sym, "auxGetDevCapsW")) { ret_stdcall(c, 3, 2u); return true; }
    if (!strcmp(sym, "auxGetVolume")) {
        uint32_t out = arg_u32(c, 1);
        if (out) mem_wr32(c->mem, out, 0u);
        ret_stdcall(c, 2, 0u);
        return true;
    }
    if (!strcmp(sym, "auxSetVolume")) { ret_stdcall(c, 2, 0u); return true; }
    if (!strcmp(sym, "mixerGetNumDevs")) { ret_stdcall(c, 0, 0u); return true; }
    if (!strcmp(sym, "mixerOpen")) {
        uint32_t out = arg_u32(c, 0);
        if (out) mem_wr32(c->mem, out, 0u);
        ret_stdcall(c, 5, 2u); /* MMSYSERR_NODRIVER */
        return true;
    }
    if (!strcmp(sym, "mixerClose")) { ret_stdcall(c, 1, 0u); return true; }
    if (!strcmp(sym, "mixerSetControlDetails")) { ret_stdcall(c, 3, 2u); return true; }
    if (!strcmp(sym, "mixerGetControlDetailsA") || !strcmp(sym, "mixerGetControlDetailsW")) { ret_stdcall(c, 3, 2u); return true; }
    if (!strcmp(sym, "mixerGetLineControlsA") || !strcmp(sym, "mixerGetLineControlsW")) { ret_stdcall(c, 3, 2u); return true; }
    if (!strcmp(sym, "mixerGetLineInfoA") || !strcmp(sym, "mixerGetLineInfoW")) { ret_stdcall(c, 3, 2u); return true; }
    if (!strcmp(sym, "mciGetErrorStringA") || !strcmp(sym, "mciGetErrorStringW")) {
        write_cstr(c, arg_u32(c, 1), arg_u32(c, 2), "unsupported");
        ret_stdcall(c, 3, 1u);
        return true;
    }
    if (!strcmp(sym, "mciSendStringA") || !strcmp(sym, "mciSendStringW")) {
        const uint32_t ret_va = arg_u32(c, 1), cap = arg_u32(c, 2);
        if (ret_va && cap) write_cstr(c, ret_va, cap, "");
        ret_stdcall(c, 4, 288u); /* MCIERR_DEVICE_NOT_INSTALLED */
        return true;
    }
    if (!strcmp(sym, "mciSendCommandA") || !strcmp(sym, "mciSendCommandW")) { ret_stdcall(c, 4, 288u); return true; }
    if (!strcmp(sym, "waveOutOpen")) { ret_stdcall(c, 6, 6u); return true; }
    if (!strcmp(sym, "waveOutClose")) { ret_stdcall(c, 1, 0u); return true; }
    if (!strcmp(sym, "DirectInput8Create") || !strcmp(sym, "DirectDrawCreate") || !strcmp(sym, "DirectSoundCreate")) {
        ret_stdcall(c, !strcmp(sym, "DirectInput8Create") ? 5u : 3u, 0x80040154u);
        return true;
    }

    /* ---- WSOCK32: non-blocking offline stubs ------------------------ */
    if (!strcmp(sym, "WSAStartup")) {
        uint32_t data = arg_u32(c, 1);
        if (data) mem_wr16(c->mem, data + 0, 0x0202u);
        ret_stdcall(c, 2, 0u);
        return true;
    }
    if (!strcmp(sym, "WSACleanup")) { ret_stdcall(c, 0, 0u); return true; }
    if (!strcmp(sym, "WSAGetLastError")) { ret_stdcall(c, 0, 10050u); return true; } /* WSAENETDOWN */
    if (!strcmp(sym, "socket")) { ret_stdcall(c, 3, 0xFFFFFFFFu); return true; }
    if (!strcmp(sym, "bind") || !strcmp(sym, "connect") || !strcmp(sym, "listen") ||
        !strcmp(sym, "setsockopt") || !strcmp(sym, "ioctlsocket") ||
        !strcmp(sym, "WSAAsyncSelect") || !strcmp(sym, "send") || !strcmp(sym, "recv") ||
        !strcmp(sym, "sendto") || !strcmp(sym, "recvfrom")) {
        static const struct { const char* n; uint32_t a; } k[] = {
            { "bind", 3 }, { "connect", 3 }, { "listen", 2 }, { "setsockopt", 5 },
            { "ioctlsocket", 3 }, { "WSAAsyncSelect", 4 }, { "send", 4 }, { "recv", 4 },
            { "sendto", 6 }, { "recvfrom", 6 },
        };
        for (unsigned i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
            if (!strcmp(sym, k[i].n)) {
                ret_stdcall(c, k[i].a, 0xFFFFFFFFu);
                return true;
            }
        }
        return false;
    }
    if (!strcmp(sym, "accept")) { ret_stdcall(c, 3, 0xFFFFFFFFu); return true; }
    if (!strcmp(sym, "closesocket")) { ret_stdcall(c, 1, 0u); return true; }
    if (!strcmp(sym, "htonl") || !strcmp(sym, "ntohl")) {
        ret_stdcall(c, 1, bswap32(arg_u32(c, 0)));
        return true;
    }
    if (!strcmp(sym, "htons") || !strcmp(sym, "ntohs")) {
        uint32_t v = arg_u32(c, 0);
        ret_stdcall(c, 1, ((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu));
        return true;
    }
    if (!strcmp(sym, "inet_addr")) { ret_stdcall(c, 1, 0xFFFFFFFFu); return true; }
    if (!strcmp(sym, "gethostbyname")) { ret_stdcall(c, 1, 0u); return true; }
    if (!strcmp(sym, "WSAAsyncGetHostByName")) { ret_stdcall(c, 5, 0u); return true; }
    if (!strcmp(sym, "WSACancelAsyncRequest")) { ret_stdcall(c, 1, 0u); return true; }

    return false;
}
