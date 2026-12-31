/* Scriptable deterministic headless simulator & diagnostic host for Westward Kingdoms.
 *
 * Combines Torque/GL headless rendering with scriptable simulation DSL,
 * live [UI_PROBE] introspection, --trace-at burst tracing, --verify-audio headless PCM RMS
 * verification, --alarm watchdog, and indirect call_ring + .text backtrace crash diagnostics.
 *
 * Script DSL (--script "<events>"):
 *   M:<f>:<x>:<y>      Mouse move (hover)
 *   L:<f>:<x>:<y>      Left click
 *   R:<f>:<x>:<y>      Right click
 *   B:<f>:<x>:<y>      LMB press (begin drag/lasso)
 *   E:<f>:<x>:<y>      LMB release (end drag/lasso)
 *   K:<f>:<vk>         Key tap (dec or 0x hex; e.g. 0x70=F1, 0x1B=ESC, 0x52='R')
 *   D:<f>:<vk>         Key down
 *   U:<f>:<vk>         Key up
 *   T:<f>:<ascii>      Inject ASCII WM_CHAR string
 *   C:<f>:<dx>:<dy>    Analog camera pad vector (-1000..1000)
 *   W:<f>:<width>      Set wide_game_w (0=Classic 4:3, 1366=Wide 16:9, 1600=Full Wide)
 *   P:<f>              Emit [UI_PROBE] telemetry line & capture snapshot PNG if --dump-png set
 */
#define _GNU_SOURCE
#include "wwk_host.h"
#include <execinfo.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <zlib.h>

static WWProcess* g_crash_proc = NULL;

static void on_crash_sig(int sig, siginfo_t* si, void* uctx) {
    uintptr_t addr = (uintptr_t)(si ? si->si_addr : NULL);
    uintptr_t base = g_crash_proc ? (uintptr_t)g_crash_proc->cpu.mem : 0;
    int64_t gva = (int64_t)(addr - base);
    fprintf(stderr, "\n[CRASH] sig=%d last_fn=0x%08x last_import=%s!%s\n",
            sig, g_wwk_last_va,
            g_wwk_last_dll ? g_wwk_last_dll : "?",
            g_wwk_last_sym ? g_wwk_last_sym : "?");
    fprintf(stderr, "  si_addr=%p arena=%p guest_va=0x%llx\n",
            si ? si->si_addr : NULL, (void*)base, (unsigned long long)gva);
    if (g_crash_proc) {
        CpuContext* c = &g_crash_proc->cpu;
        fprintf(stderr, "  eax=0x%08x ebx=0x%08x ecx=0x%08x edx=0x%08x\n", c->eax, c->ebx, c->ecx, c->edx);
        fprintf(stderr, "  esi=0x%08x edi=0x%08x ebp=0x%08x esp=0x%08x\n", c->esi, c->edi, c->ebp, c->esp);
        fprintf(stderr, "  frames=%llu heap_next=0x%08x esp_now=0x%08x esp_high=0x%08x imports=%u\n",
                (unsigned long long)g_crash_proc->frame_count, g_crash_proc->heap_next,
                g_wwk_esp_now, g_wwk_esp_high, g_wwk_import_count);
        wwk_dump_call_ring(stderr);
        wwk_dump_import_ring(stderr);
        wwk_dump_guest_backtrace(c, stderr);
    }
    ucontext_t* uc = (ucontext_t*)uctx;
    uintptr_t pc = 0;
#if defined(__aarch64__)
    pc = (uintptr_t)uc->uc_mcontext.pc;
#elif defined(__x86_64__)
    pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#endif
    fprintf(stderr, "  fault_pc=0x%lx\n", (unsigned long)pc);
    void* frames[32];
    int nframes = backtrace(frames, 32);
    backtrace_symbols_fd(frames, nframes, 2);
    fflush(stderr);
    _exit(128 + sig);
}

static uint64_t host_mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void mkdir_p(const char* dir) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char* q = tmp + 1; *q; q++) {
        if (*q == '/') {
            *q = '\0';
            mkdir(tmp, 0755);
            *q = '/';
        }
    }
    mkdir(tmp, 0755);
}

static uint32_t crc32_chunk(const char type[4], const uint8_t* data, size_t len) {
    uint32_t c = (uint32_t)crc32(0L, Z_NULL, 0);
    c = (uint32_t)crc32(c, (const Bytef*)type, 4);
    if (len) c = (uint32_t)crc32(c, (const Bytef*)data, (uInt)len);
    return c;
}

static void write_be32(FILE* f, uint32_t v) {
    uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
    fwrite(b, 1, 4, f);
}

static void write_png_chunk(FILE* f, const char type[4], const uint8_t* data, size_t len) {
    write_be32(f, (uint32_t)len);
    fwrite(type, 1, 4, f);
    if (len) fwrite(data, 1, len, f);
    write_be32(f, crc32_chunk(type, data, len));
}

static bool save_rgba_png(const char* path, const uint32_t* rgba, int w, int h) {
    size_t raw_sz = (size_t)h * (1u + (size_t)w * 4u);
    uint8_t* raw = (uint8_t*)malloc(raw_sz);
    if (!raw) return false;
    for (int y = 0; y < h; y++) {
        uint8_t* row = raw + (size_t)y * (1u + (size_t)w * 4u);
        row[0] = 0;
        memcpy(row + 1, rgba + (size_t)y * (size_t)w, (size_t)w * 4u);
    }
    uLongf zsz = compressBound((uLong)raw_sz);
    uint8_t* zbuf = (uint8_t*)malloc(zsz);
    if (!zbuf || compress2(zbuf, &zsz, raw, (uLong)raw_sz, 3) != Z_OK) {
        free(raw); free(zbuf); return false;
    }
    free(raw);
    FILE* f = fopen(path, "wb");
    if (!f) { free(zbuf); return false; }
    static const uint8_t sig[8] = {137,80,78,71,13,10,26,10};
    fwrite(sig, 1, 8, f);
    uint8_t ihdr[13] = {
        (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
        (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h,
        8, 6, 0, 0, 0
    };
    write_png_chunk(f, "IHDR", ihdr, 13);
    write_png_chunk(f, "IDAT", zbuf, zsz);
    write_png_chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(zbuf);
    return true;
}

typedef enum {
    EV_MOVE = 0,
    EV_LCLICK,
    EV_RCLICK,
    EV_LDOWN,
    EV_LUP,
    EV_KEY_TAP,
    EV_KEY_DOWN,
    EV_KEY_UP,
    EV_CHAR,
    EV_CAM_PAD,
    EV_WIDE,
    EV_PROBE,
} ScriptKind;

typedef struct {
    uint64_t frame;
    ScriptKind kind;
    int32_t a;
    int32_t b;
} ScriptEvent;

#define MAX_SCRIPT_EVENTS 512

typedef struct {
    WWProcess* proc;
    const char* dump_dir;
    const char* save_dir;
    uint32_t dump_every;
    uint64_t t_first_frame_us;
    uint64_t t_last_frame_us;
    uint64_t nonblack_frames;
    uint32_t last_crc;

    // Modes
    bool profile_gameplay;
    bool check_sandbox;
    bool clean_exit;
    bool post_gameplay_exit;
    bool save_load;
    bool quests_menus;
    bool verify_audio;
    int wide_test_w;
    uint64_t trace_at;

    // Script events
    ScriptEvent events[MAX_SCRIPT_EVENTS];
    int event_count;

    // Telemetry
    int last_fb_w;
    int last_fb_h;
    float last_audio_rms;
    float max_audio_rms;
    float base_fov_deg;
    float wide_1366_fov_deg;

    int stage;
    uint64_t stage_frame;
    char prev_root[64];
    char prev_top[64];
    bool want_snapshot_now;
    char snapshot_tag[48];

    bool saw_main_menu;
    bool saw_ime_visible;
    bool saw_ime_text_ok;
    bool saw_sandbox_gui;
    bool saw_in_game;
    bool saw_exit_dialog;
    bool saw_game_quit_dialog;
    bool saw_wide_1366;
    bool saw_wide_1600;
    bool saw_classic_restore;
    bool saw_save_gui;
    bool saw_save_done;
    bool saw_load_gui;
    bool saw_load_done;
    bool saw_continue_done;
    bool saw_quest_dialog;
    bool saw_quest_screen;
    bool saw_xp_gui;
    bool saw_help_gui;
    bool saw_options_gui;
    bool saw_badge_gui;
    bool sandbox_unlocked;
} HostCtx;

static bool seed_sandbox_unlocked_profile(const char* save_dir) {
    if (!save_dir || !save_dir[0]) return false;
    char dir[512], king_dir[512], path[512];
    snprintf(dir, sizeof(dir), "%s/downloads/Sandlot Games/Westward Kingdoms/Profiles", save_dir);
    snprintf(king_dir, sizeof(king_dir), "%s/King", dir);
    mkdir_p(king_dir);

    // 1. Profiles.dat (86 bytes): [uint32 current_idx=0]["C:/WestwardKingdomsDownload\Sandlot Games\Westward Kingdoms\Profiles\Profiles.dat\0"]
    static const char kProfilesPath[] =
        "C:/WestwardKingdomsDownload\\Sandlot Games\\Westward Kingdoms\\Profiles\\Profiles.dat";
    snprintf(path, sizeof(path), "%s/Profiles.dat", dir);
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    uint32_t cur_idx = 0;
    fwrite(&cur_idx, 4, 1, f);
    fwrite(kProfilesPath, 1, sizeof(kProfilesPath), f);
    fclose(f);

    // 2. King.WestwardKingdoms (46 bytes): version=0xB7, wchar_len=5 ("King\0"), last_slot=-1, reserved zeros
    static const uint8_t kKingMeta[46] = {
        0xb7, 0x00, 0x00, 0x00, 0x05, 0x00, 0x00, 0x00,
        'K',  0x00, 'i',  0x00, 'n',  0x00, 'g',  0x00, 0x00, 0x00,
        0xff, 0xff, 0xff, 0xff
    };
    snprintf(path, sizeof(path), "%s/King.WestwardKingdoms", dir);
    f = fopen(path, "wb");
    if (!f) return false;
    fwrite(kKingMeta, 1, sizeof(kKingMeta), f);
    fclose(f);

    // 3. King/profile.slg (13 bytes): badge_count=0, stream_pos=4, useTutorial=0 (Sandbox unlocked), stream_pos=9
    static const uint8_t kKingSlg[13] = {
        0x00, 0x00, 0x00, 0x00,
        0x04, 0x00, 0x00, 0x00,
        0x00,
        0x09, 0x00, 0x00, 0x00
    };
    snprintf(path, sizeof(path), "%s/profile.slg", king_dir);
    f = fopen(path, "wb");
    if (!f) return false;
    fwrite(kKingSlg, 1, sizeof(kKingSlg), f);
    fclose(f);
    return true;
}

static void inject_click(WWProcess* p, int x, int y) {
    int sw = (p->screen_w >= 640) ? p->screen_w : 1024;
    int sh = (p->screen_h >= 480) ? p->screen_h : 768;
    int sx = (sw == 1024) ? x : (x * sw) / 1024;
    int sy = (sh == 768) ? y : (y * sh) / 768;
    ww_inject_mouse_move(p, sx, sy, true);
    ww_inject_mouse_button(p, 1, true, sx, sy, false);
    ww_inject_mouse_button(p, 1, false, sx, sy, false);
}

static void inject_rclick(WWProcess* p, int x, int y) {
    int sw = (p->screen_w >= 640) ? p->screen_w : 1024;
    int sh = (p->screen_h >= 480) ? p->screen_h : 768;
    int sx = (sw == 1024) ? x : (x * sw) / 1024;
    int sy = (sh == 768) ? y : (y * sh) / 768;
    ww_inject_mouse_move(p, sx, sy, true);
    ww_inject_mouse_button(p, 2, true, sx, sy, false);
    ww_inject_mouse_button(p, 2, false, sx, sy, false);
}

static void inject_text(WWProcess* p, const char* s) {
    for (const char* c = s; *c; c++) {
        ww_inject_char(p, (uint16_t)(unsigned char)*c);
    }
}

static void request_snap(HostCtx* hc, const char* tag) {
    hc->want_snapshot_now = true;
    snprintf(hc->snapshot_tag, sizeof(hc->snapshot_tag), "%s", tag);
}

static void emit_ui_probe(HostCtx* hc, uint64_t f) {
    WWProcess* p = hc->proc;
    float fov = wwk_hooks_get_fov_deg(p);
    fprintf(stderr,
            "[UI_PROBE f=%llu] root='%s' top='%s' layers=%d in_game=%d has_sel=%d "
            "placing=%d can_rot=%d ime=%d ime_text='%s' fb=%dx%d screen=%dx%d fov=%.2f audio_rms=%.4f\n",
            (unsigned long long)f, p->root_gui_name, p->top_gui_name, p->canvas_layers,
            (int)p->in_gameplay_gui, (int)p->has_selection,
            (int)p->placing_building, (int)p->can_rotate_building,
            (int)p->ime_visible, p->ime_text,
            hc->last_fb_w, hc->last_fb_h, p->screen_w, p->screen_h,
            fov, hc->last_audio_rms);
}

static void parse_script(HostCtx* hc, const char* spec) {
    const char* s = spec;
    while (s && *s && hc->event_count < MAX_SCRIPT_EVENTS) {
        while (*s == ',' || *s == ' ') s++;
        if (!*s) break;
        char kind = *s++;
        if (*s == ':') s++;
        unsigned long f = strtoul(s, (char**)&s, 10);
        if (*s == ':') s++;
        if (kind == 'M' || kind == 'L' || kind == 'R' || kind == 'B' || kind == 'E' || kind == 'C') {
            long x = strtol(s, (char**)&s, 10);
            if (*s == ':') s++;
            long y = strtol(s, (char**)&s, 10);
            ScriptEvent* ev = &hc->events[hc->event_count++];
            ev->frame = (uint64_t)f;
            ev->kind = (kind == 'M') ? EV_MOVE :
                       (kind == 'L') ? EV_LCLICK :
                       (kind == 'R') ? EV_RCLICK :
                       (kind == 'B') ? EV_LDOWN :
                       (kind == 'E') ? EV_LUP : EV_CAM_PAD;
            ev->a = (int32_t)x;
            ev->b = (int32_t)y;
        } else if (kind == 'K' || kind == 'D' || kind == 'U') {
            unsigned long vk = strtoul(s, (char**)&s, 0);
            ScriptEvent* ev = &hc->events[hc->event_count++];
            ev->frame = (uint64_t)f;
            ev->kind = (kind == 'K') ? EV_KEY_TAP : (kind == 'D' ? EV_KEY_DOWN : EV_KEY_UP);
            ev->a = (int32_t)vk;
        } else if (kind == 'W') {
            long w = strtol(s, (char**)&s, 10);
            ScriptEvent* ev = &hc->events[hc->event_count++];
            ev->frame = (uint64_t)f;
            ev->kind = EV_WIDE;
            ev->a = (int32_t)w;
        } else if (kind == 'P') {
            ScriptEvent* ev = &hc->events[hc->event_count++];
            ev->frame = (uint64_t)f;
            ev->kind = EV_PROBE;
        } else if (kind == 'T') {
            while (*s && *s != ',' && hc->event_count < MAX_SCRIPT_EVENTS) {
                ScriptEvent* ev = &hc->events[hc->event_count++];
                ev->frame = (uint64_t)f;
                ev->kind = EV_CHAR;
                ev->a = (int32_t)(uint8_t)(*s++);
            }
        }
        while (*s && *s != ',') s++;
    }
}

static void step_script_events(HostCtx* hc, uint64_t f) {
    WWProcess* p = hc->proc;
    if (hc->trace_at > 0) {
        if (f == hc->trace_at) {
            p->trace_imports = true;
            p->trace_gl = true;
            p->trace_vfs = true;
            emit_ui_probe(hc, f);
        } else if (f == hc->trace_at + 4) {
            p->trace_imports = false;
            p->trace_gl = false;
            p->trace_vfs = false;
        }
    }
    for (int i = 0; i < hc->event_count; i++) {
        const ScriptEvent* ev = &hc->events[i];
        if (ev->frame != f) continue;
        switch (ev->kind) {
            case EV_MOVE:
                ww_inject_mouse_move(p, ev->a, ev->b, false);
                break;
            case EV_LCLICK:
                inject_click(p, ev->a, ev->b);
                break;
            case EV_RCLICK:
                inject_rclick(p, ev->a, ev->b);
                break;
            case EV_LDOWN:
                ww_inject_mouse_move(p, ev->a, ev->b, true);
                ww_inject_mouse_button(p, 1, true, ev->a, ev->b, false);
                break;
            case EV_LUP:
                ww_inject_mouse_button(p, 1, false, ev->a, ev->b, false);
                break;
            case EV_KEY_TAP:
                ww_inject_key(p, (uint32_t)ev->a, true);
                ww_inject_key(p, (uint32_t)ev->a, false);
                break;
            case EV_KEY_DOWN:
                ww_inject_key(p, (uint32_t)ev->a, true);
                break;
            case EV_KEY_UP:
                ww_inject_key(p, (uint32_t)ev->a, false);
                break;
            case EV_CHAR:
                ww_inject_char(p, (uint16_t)ev->a);
                break;
            case EV_CAM_PAD:
                ww_set_camera_pad_vec(p, (int16_t)ev->a, (int16_t)ev->b);
                break;
            case EV_WIDE:
                atomic_store(&p->wide_game_w, ev->a);
                break;
            case EV_PROBE:
                emit_ui_probe(hc, f);
                if (hc->dump_dir) {
                    char tag[48];
                    snprintf(tag, sizeof(tag), "probe_%llu", (unsigned long long)f);
                    request_snap(hc, tag);
                }
                break;
        }
    }
}

static void step_automation(HostCtx* hc, uint64_t f) {
    WWProcess* p = hc->proc;
    if (strcmp(hc->prev_root, p->root_gui_name) != 0 || strcmp(hc->prev_top, p->top_gui_name) != 0) {
        fprintf(stderr, "[host] f=%llu GUI root='%s' top='%s' layers=%d ime=%d in_game=%d\n",
                (unsigned long long)f, p->root_gui_name, p->top_gui_name, p->canvas_layers,
                (int)p->ime_visible, (int)p->in_gameplay_gui);
        snprintf(hc->prev_root, sizeof(hc->prev_root), "%s", p->root_gui_name);
        snprintf(hc->prev_top, sizeof(hc->prev_top), "%s", p->top_gui_name);
        if (hc->dump_dir) {
            char tag[48];
            snprintf(tag, sizeof(tag), "gui_%s", p->top_gui_name[0] ? p->top_gui_name : "none");
            request_snap(hc, tag);
        }
    }

    if (strcmp(p->top_gui_name, "MainMenuGui") == 0) hc->saw_main_menu = true;
    if (p->ime_visible) {
        hc->saw_ime_visible = true;
        if (strstr(p->ime_text, "King") != NULL) hc->saw_ime_text_ok = true;
    }
    if (strcasecmp(p->top_gui_name, "SandboxMapGui") == 0) hc->saw_sandbox_gui = true;
    if (strcasecmp(p->top_gui_name, "saveGameGui") == 0) hc->saw_save_gui = true;
    if (strcasecmp(p->top_gui_name, "loadGameGui") == 0) hc->saw_load_gui = true;
    if (strcasecmp(p->top_gui_name, "TaskDialogGui") == 0) hc->saw_quest_dialog = true;
    if (strcasecmp(p->top_gui_name, "QuestScreenGui") == 0) hc->saw_quest_screen = true;
    if (strcasecmp(p->top_gui_name, "ExperienceGui") == 0) hc->saw_xp_gui = true;
    if (strcasecmp(p->top_gui_name, "HelpGui") == 0) hc->saw_help_gui = true;
    if (strcasecmp(p->top_gui_name, "GameOptionsGui") == 0) hc->saw_options_gui = true;
    if (strcasecmp(p->top_gui_name, "BadgeSetGui1") == 0 || strcasecmp(p->top_gui_name, "BadgeGui") == 0)
        hc->saw_badge_gui = true;
    if (p->in_gameplay_gui) hc->saw_in_game = true;

    step_script_events(hc, f);

    if (!hc->profile_gameplay && !hc->check_sandbox && !hc->clean_exit &&
        !hc->post_gameplay_exit && !hc->save_load && !hc->quests_menus) {
        return;
    }

    // ---- 1. Clean Exit from Main Menu (verified WK game.wwk .gui.dso coordinates) ----
    if (hc->clean_exit) {
        if (hc->stage == 0 && strcmp(p->top_gui_name, "MainMenuGui") == 0 && p->canvas_layers == 1) {
            hc->stage = 1; hc->stage_frame = f;
        } else if (hc->stage == 1) {
            if (strcmp(p->top_gui_name, "MainMenuGui") != 0 || p->canvas_layers != 1) {
                hc->stage = 0;
            } else if (f >= hc->stage_frame + 40) {
                // WK MainMenuGui Exit: pos (42, 666) size 190x62 -> center (137, 697)
                fprintf(stderr, "[host] f=%llu clicking WK Exit (137, 697)\n", (unsigned long long)f);
                inject_click(p, 137, 697);
                hc->stage = 2; hc->stage_frame = f;
            }
        } else if (hc->stage == 2 && strcmp(p->top_gui_name, "ExitGameGui") == 0) {
            hc->saw_exit_dialog = true;
            request_snap(hc, "exit_dlg");
            hc->stage = 3; hc->stage_frame = f;
        } else if (hc->stage == 3 && f >= hc->stage_frame + 15) {
            // WK ExitGameGui Yes: pos (559, 470) size 165x42 -> center (641, 491)
            fprintf(stderr, "[host] f=%llu clicking WK ExitGameGui Yes (641, 491)\n", (unsigned long long)f);
            inject_click(p, 641, 491);
            hc->stage = 4; hc->stage_frame = f;
        } else if (hc->stage == 4 && f >= hc->stage_frame + 30 && !p->exited) {
            inject_click(p, 641, 491);
            hc->stage_frame = f;
        }
        return;
    }

    // ---- 2. Shared Profile Creation + Campaign / Sandbox / Widescreen / Post-Gameplay / SaveLoad / Quests ----
    if (strcmp(p->top_gui_name, "NotificationGui") == 0) {
        if (hc->stage < 2) {
            hc->stage = 0;
            hc->stage_frame = f;
        } else if (f >= hc->stage_frame + 15) {
            // WK NotificationGui Okay: pos (433, 441) size 165x42 -> center (515, 462)
            fprintf(stderr, "[host] f=%llu clicking NotificationGui Okay (515, 462)\n", (unsigned long long)f);
            inject_click(p, 515, 462);
            hc->stage_frame = f;
        }
        return;
    }

    if (strcasecmp(p->top_gui_name, "TaskDialogGui") == 0) {
        if (f >= hc->stage_frame + 15) {
            request_snap(hc, "quest_dialog");
            // WK TaskDialogGui: TaskDlgMoreBtn (425, 520 165x42 -> 507, 541), TaskDlgAcceptBtn/OkBtn (597, 520 -> 679, 541)
            fprintf(stderr, "[host] f=%llu on TaskDialogGui! Clicking More/Ok (507, 541) & Accept (679, 541)\n",
                    (unsigned long long)f);
            inject_click(p, 507, 541);
            inject_click(p, 679, 541);
            hc->stage_frame = f;
        }
        return;
    }

    if (hc->stage == 0 && strcmp(p->top_gui_name, "MainMenuGui") == 0 && p->canvas_layers == 1) {
        hc->stage = 1; hc->stage_frame = f;
    } else if (hc->stage == 1) {
        if (strcmp(p->top_gui_name, "MainMenuGui") != 0 || p->canvas_layers != 1) {
            hc->stage = 0;
        } else if (f >= hc->stage_frame + 40) {
            if (hc->quests_menus && !hc->saw_help_gui) {
                // WK MainMenuGui Help: (798, 667) -> opens native HelpGui!
                fprintf(stderr, "[host] f=%llu clicking WK MainMenuGui Help (895, 700)\n", (unsigned long long)f);
                inject_click(p, 895, 700);
                hc->stage = 101; hc->stage_frame = f;
            } else if (hc->check_sandbox) {
                request_snap(hc, "menu_sandbox");
                // WK MainMenuGui Sandbox: (787, 304) 213x78 -> (893, 343)
                fprintf(stderr, "[host] f=%llu clicking Sandbox (893, 343)\n", (unsigned long long)f);
                inject_click(p, 893, 343);
                hc->stage = 2; hc->stage_frame = f;
            } else {
                // WK MainMenuGui New Game: (787, 58) 213x78 -> (893, 97)
                fprintf(stderr, "[host] f=%llu clicking New Game (893, 97)\n", (unsigned long long)f);
                inject_click(p, 893, 97);
                hc->stage = 2; hc->stage_frame = f;
            }
        }
    } else if (hc->stage == 101 && strcasecmp(p->top_gui_name, "HelpGui") == 0 && f >= hc->stage_frame + 15) {
        request_snap(hc, "help_gui");
        // WK HelpGui Back: (925, 2) 92x90 -> (971, 47)
        fprintf(stderr, "[host] f=%llu on HelpGui! Clicking Back (971, 47)\n", (unsigned long long)f);
        inject_click(p, 971, 47);
        hc->stage = 0; hc->stage_frame = f;
    } else if (hc->stage == 2 && strcmp(p->top_gui_name, "profileStart") == 0 && f >= hc->stage_frame + 15) {
        request_snap(hc, "profile_start");
        // WK profileStart ProfileCtrl0: (206, 140) 397x57 -> (404, 168)
        fprintf(stderr, "[host] f=%llu clicking ProfileCtrl0 (404, 168)\n", (unsigned long long)f);
        inject_click(p, 404, 168);
        hc->stage = 3; hc->stage_frame = f;
    } else if ((hc->stage == 2 || hc->stage == 3) && strcmp(p->top_gui_name, "createProfile") == 0 && f >= hc->stage_frame + 15) {
        // WK createProfileTextField: (368, 384) 275x34 -> (505, 401)
        fprintf(stderr, "[host] f=%llu focusing createProfileTextField (505, 401) & typing 'King' (ime=%d)\n",
                (unsigned long long)f, (int)p->ime_visible);
        inject_click(p, 505, 401);
        inject_text(p, "King");
        hc->stage = 4; hc->stage_frame = f;
    } else if (hc->stage == 4 && strcmp(p->top_gui_name, "createProfile") == 0 && f >= hc->stage_frame + 15) {
        emit_ui_probe(hc, f);
        request_snap(hc, "create_profile_typed");
        // WK createProfile Okaybtn: (603, 508) 165x42 -> (685, 529)
        fprintf(stderr, "[host] f=%llu clicking createProfile Okay (685, 529) ime=%d text='%s'\n",
                (unsigned long long)f, (int)p->ime_visible, p->ime_text);
        inject_click(p, 685, 529);
        hc->stage = 5; hc->stage_frame = f;
    } else if (hc->stage == 5 && strcmp(p->top_gui_name, "profileStart") == 0 && f >= hc->stage_frame + 15) {
        // WK profileStart Return: (316, 538) 165x42 -> (398, 559)
        fprintf(stderr, "[host] f=%llu clicking profileStart Return (398, 559)\n", (unsigned long long)f);
        inject_click(p, 398, 559);
        hc->stage_frame = f;
    } else if (hc->stage == 5 && strcmp(p->top_gui_name, "MainMenuGui") == 0 && p->canvas_layers == 1 && f >= hc->stage_frame + 20) {
        if (hc->check_sandbox) {
            request_snap(hc, "menu_with_profile");
            fprintf(stderr, "[host] f=%llu clicking Sandbox (893, 343)\n", (unsigned long long)f);
            inject_click(p, 893, 343);
            hc->stage = 6; hc->stage_frame = f;
        } else {
            fprintf(stderr, "[host] f=%llu clicking New Game (893, 97)\n", (unsigned long long)f);
            inject_click(p, 893, 97);
            hc->stage = 8; hc->stage_frame = f;
        }
    } else if ((hc->stage == 2 || hc->stage == 5 || hc->stage == 6) && hc->check_sandbox &&
               strcmp(p->top_gui_name, "selectCharacterGui") == 0 && f >= hc->stage_frame + 15) {
        // WK Sandbox hero select: HeroButton0 (Princess Catherine) (576, 34) 351x343 -> (751, 205)
        fprintf(stderr, "[host] f=%llu Sandbox hero select: clicking HeroButton0 (751, 205)\n", (unsigned long long)f);
        inject_click(p, 751, 205);
        hc->stage = 61; hc->stage_frame = f;
    } else if (hc->stage == 61 && strcmp(p->top_gui_name, "selectCharacterGui") == 0 && f >= hc->stage_frame + 15) {
        // WK HeroPlay: (845, 636) 140x114 -> (915, 693)
        fprintf(stderr, "[host] f=%llu Sandbox hero select: clicking Play (915, 693)\n", (unsigned long long)f);
        inject_click(p, 915, 693);
        hc->stage = 62; hc->stage_frame = f;
    } else if ((hc->stage == 2 || hc->stage == 6 || hc->stage == 62) &&
               strcmp(p->top_gui_name, "SandboxMapGui") == 0 && f >= hc->stage_frame + 15) {
        request_snap(hc, "sandbox_blackguard");
        // Verify all 3 built-in WK Sandbox maps: click SandboxMap2 (Friars Forest) at (269, 216)
        fprintf(stderr, "[host] f=%llu on SandboxMapGui (Black Guard Keep)! Clicking Friars Forest (269, 216)\n",
                (unsigned long long)f);
        inject_click(p, 269, 216);
        hc->stage = 63; hc->stage_frame = f;
    } else if (hc->stage == 63 && strcmp(p->top_gui_name, "SandboxMapGui") == 0 && f >= hc->stage_frame + 15) {
        request_snap(hc, "sandbox_friars");
        // Click SandboxMap3 (Highland Hills) at (269, 308)
        fprintf(stderr, "[host] f=%llu on SandboxMapGui (Friars Forest)! Clicking Highland Hills (269, 308)\n",
                (unsigned long long)f);
        inject_click(p, 269, 308);
        hc->stage = 64; hc->stage_frame = f;
    } else if (hc->stage == 64 && strcmp(p->top_gui_name, "SandboxMapGui") == 0 && f >= hc->stage_frame + 15) {
        request_snap(hc, "sandbox_highland");
        // WK SandboxMapGui Play: (0+845, 600+36) 140x114 -> (915, 693)
        fprintf(stderr, "[host] f=%llu on SandboxMapGui (Highland Hills)! Clicking Play (915, 693)\n",
                (unsigned long long)f);
        inject_click(p, 915, 693);
        hc->stage = 7; hc->stage_frame = f;
    } else if ((hc->stage == 2 || hc->stage == 5 || hc->stage == 8) && !hc->check_sandbox &&
               strcmp(p->top_gui_name, "selectCharacterGui") == 0 && f >= hc->stage_frame + 15) {
        // WK HeroButton0 (Princess Catherine): (576, 34) 351x343 -> (751, 205)
        fprintf(stderr, "[host] f=%llu selecting HeroButton0 (751, 205)\n", (unsigned long long)f);
        inject_click(p, 751, 205);
        hc->stage = 9; hc->stage_frame = f;
    } else if (hc->stage == 9 && strcmp(p->top_gui_name, "selectCharacterGui") == 0 && f >= hc->stage_frame + 15) {
        request_snap(hc, "hero_selected");
        // WK HeroPlay: (845, 636) 140x114 -> (915, 693)
        fprintf(stderr, "[host] f=%llu clicking selectCharacterGui Play (915, 693)\n", (unsigned long long)f);
        inject_click(p, 915, 693);
        hc->stage = 12; hc->stage_frame = f;
    } else if (hc->stage == 12 && strcmp(p->top_gui_name, "TutorialSelectGui") == 0 && f >= hc->stage_frame + 15) {
        request_snap(hc, "tutorial_select");
        if (hc->quests_menus) {
            // WK TutorialSelectGui No (play tutorial -> triggers quest dialogs!): (295, 406) 165x42 -> (377, 427)
            fprintf(stderr, "[host] f=%llu clicking TutorialSelectGui No (play tutorial/quests!) (377, 427)\n",
                    (unsigned long long)f);
            inject_click(p, 377, 427);
        } else {
            // WK TutorialSelectGui Yes (skip tutorial): (577, 406) 165x42 -> (659, 427)
            fprintf(stderr, "[host] f=%llu clicking TutorialSelectGui Yes (659, 427)\n", (unsigned long long)f);
            inject_click(p, 659, 427);
        }
        hc->stage = 8; hc->stage_frame = f;
    } else if ((hc->stage == 7 || hc->stage == 8 || hc->stage == 12) && p->in_gameplay_gui &&
               strcmp(p->top_gui_name, "PlayGui") == 0 && f >= hc->stage_frame + 25) {
        hc->base_fov_deg = wwk_hooks_get_fov_deg(p);
        emit_ui_probe(hc, f);
        request_snap(hc, "gameplay_hud");
        fprintf(stderr, "[host] f=%llu REACHED LIVE 3D GAMEPLAY (PlayGui)! Testing F1 Hero select + pan + zoom...\n",
                (unsigned long long)f);
        ww_inject_key(p, 0x70u /* VK_F1 */, true);
        ww_inject_key(p, 0x70u /* VK_F1 */, false);
        ww_set_camera_pad_vec(p, 800, 0);
        ww_inject_mouse_wheel(p, 120, 512, 384);
        hc->stage = 10; hc->stage_frame = f;
    } else if (hc->stage == 10 && f >= hc->stage_frame + 20) {
        ww_set_camera_pad_vec(p, 0, 0);
        emit_ui_probe(hc, f);
        request_snap(hc, "gameplay_panned");

        if (hc->wide_test_w > 1024) {
            fprintf(stderr, "[host] f=%llu toggling Hor+ widescreen -> 1366x768\n", (unsigned long long)f);
            atomic_store(&p->wide_game_w, 1366);
            hc->stage = 20; hc->stage_frame = f;
        } else if (hc->save_load) {
            fprintf(stderr, "[host] f=%llu pressing ESC to test Save Game -> Load Game -> Continue\n",
                    (unsigned long long)f);
            ww_inject_key(p, 0x1Bu /* VK_ESCAPE */, true);
            ww_inject_key(p, 0x1Bu /* VK_ESCAPE */, false);
            hc->stage = 40; hc->stage_frame = f;
        } else if (hc->quests_menus) {
            // Walk Hero with RMB, then tour QuestScreenGui -> ExperienceGui -> GameMenuGui -> Options -> BadgeSetGui1
            fprintf(stderr, "[host] f=%llu RMB moving hero + clicking Quests HUD (418, 33)\n", (unsigned long long)f);
            inject_rclick(p, 560, 420);
            inject_click(p, 418, 33);
            hc->stage = 50; hc->stage_frame = f;
        } else if (hc->post_gameplay_exit) {
            fprintf(stderr, "[host] f=%llu pressing ESC for post-gameplay exit regression test\n",
                    (unsigned long long)f);
            ww_inject_key(p, 0x1Bu /* VK_ESCAPE */, true);
            ww_inject_key(p, 0x1Bu /* VK_ESCAPE */, false);
            hc->stage = 30; hc->stage_frame = f;
        } else if (hc->profile_gameplay) {
            fprintf(stderr, "[host] f=%llu testing 'B' build hotkey + 'R' rotate + RMB cancel\n",
                    (unsigned long long)f);
            ww_inject_key(p, 'B', true);
            ww_inject_key(p, 'B', false);
            hc->stage = 15; hc->stage_frame = f;
        } else {
            hc->stage = 11; hc->stage_frame = f;
        }
    } else if (hc->stage == 40) {
        // Save/Load/Continue test: GameMenuGui -> Save (515, 245) -> saveGameGui -> SaveCtrl0 (299, 215)
        if (strcmp(p->top_gui_name, "GameMenuGui") == 0 && f >= hc->stage_frame + 12) {
            fprintf(stderr, "[host] f=%llu clicking GameMenuGui Save (515, 245)\n", (unsigned long long)f);
            inject_click(p, 515, 245);
            hc->stage = 41; hc->stage_frame = f;
        } else if (f >= hc->stage_frame + 35 && strcmp(p->top_gui_name, "PlayGui") == 0) {
            ww_inject_key(p, 0x1Bu, true); ww_inject_key(p, 0x1Bu, false);
            hc->stage_frame = f;
        }
    } else if (hc->stage == 41 && strcmp(p->top_gui_name, "saveGameGui") == 0 && f >= hc->stage_frame + 15) {
        request_snap(hc, "save_gui");
        fprintf(stderr, "[host] f=%llu on saveGameGui! Clicking SaveCtrl0 (299, 215)\n", (unsigned long long)f);
        inject_click(p, 299, 215);
        hc->stage = 42; hc->stage_frame = f;
    } else if (hc->stage == 42 && (strcmp(p->top_gui_name, "GameMenuGui") == 0 || strcmp(p->top_gui_name, "PlayGui") == 0) &&
               f >= hc->stage_frame + 15) {
        hc->saw_save_done = true;
        request_snap(hc, "after_save");
        fprintf(stderr, "[host] f=%llu SAVE SUCCEEDED (top='%s')! Proceeding to Load Slot 0...\n",
                (unsigned long long)f, p->top_gui_name);
        if (strcmp(p->top_gui_name, "PlayGui") == 0) {
            ww_inject_key(p, 0x1Bu, true); ww_inject_key(p, 0x1Bu, false);
        }
        hc->stage = 43; hc->stage_frame = f;
    } else if (hc->stage == 43 && strcmp(p->top_gui_name, "GameMenuGui") == 0 && f >= hc->stage_frame + 12) {
        fprintf(stderr, "[host] f=%llu clicking GameMenuGui Load (515, 323)\n", (unsigned long long)f);
        inject_click(p, 515, 323);
        hc->stage = 44; hc->stage_frame = f;
    } else if (hc->stage == 44 && strcmp(p->top_gui_name, "loadGameGui") == 0 && f >= hc->stage_frame + 15) {
        request_snap(hc, "load_gui");
        fprintf(stderr, "[host] f=%llu on loadGameGui! Clicking LoadCtrl0 (303, 223)\n", (unsigned long long)f);
        inject_click(p, 303, 223);
        hc->stage = 45; hc->stage_frame = f;
    } else if (hc->stage == 45 && strcmp(p->top_gui_name, "PlayGui") == 0 && f >= hc->stage_frame + 30) {
        hc->saw_load_done = true;
        request_snap(hc, "after_load");
        fprintf(stderr, "[host] f=%llu IN-GAME LOAD SUCCEEDED! Quitting to Main Menu to test Continue...\n",
                (unsigned long long)f);
        ww_inject_key(p, 0x1Bu, true); ww_inject_key(p, 0x1Bu, false);
        hc->stage = 46; hc->stage_frame = f;
    } else if (hc->stage == 46) {
        if (strcmp(p->top_gui_name, "GameMenuGui") == 0 && f >= hc->stage_frame + 12) {
            inject_click(p, 515, 561); // Quit
            hc->stage_frame = f;
        } else if (strcmp(p->top_gui_name, "GameQuitGui") == 0 && f >= hc->stage_frame + 12) {
            inject_click(p, 341, 480); // Yes, Quit
            hc->stage = 47; hc->stage_frame = f;
        }
    } else if (hc->stage == 47 && strcmp(p->top_gui_name, "MainMenuGui") == 0 && p->canvas_layers == 1 && f >= hc->stage_frame + 25) {
        request_snap(hc, "menu_with_continue");
        // WK MainMenuGui Continue: (787, 140) 213x78 -> (893, 179)
        fprintf(stderr, "[host] f=%llu on MainMenuGui! Clicking Continue (893, 179)\n", (unsigned long long)f);
        inject_click(p, 893, 179);
        hc->stage = 48; hc->stage_frame = f;
    } else if (hc->stage == 48 && strcmp(p->top_gui_name, "PlayGui") == 0 && f >= hc->stage_frame + 25) {
        hc->saw_continue_done = true;
        request_snap(hc, "after_continue");
        fprintf(stderr, "[host] f=%llu CONTINUE FROM MAIN MENU SUCCEEDED!\n", (unsigned long long)f);
        hc->stage = 11; hc->stage_frame = f;
    } else if (hc->stage == 50) {
        // Quests & Menus tour: QuestScreenGui -> ExperienceGui -> GameMenuGui -> Options -> BadgeSetGui1 -> Resume
        if (strcmp(p->top_gui_name, "QuestScreenGui") == 0 && f >= hc->stage_frame + 15) {
            request_snap(hc, "quest_screen");
            fprintf(stderr, "[host] f=%llu on QuestScreenGui! Closing (990, 32)\n", (unsigned long long)f);
            inject_click(p, 990, 32);
            hc->stage = 53; hc->stage_frame = f;
        } else if (strcmp(p->top_gui_name, "PlayGui") == 0 && f >= hc->stage_frame + 25) {
            inject_click(p, 418, 33);
            hc->stage_frame = f;
        }
    } else if (hc->stage == 53 && strcmp(p->top_gui_name, "PlayGui") == 0 && f >= hc->stage_frame + 12) {
        fprintf(stderr, "[host] f=%llu clicking Store/Experience HUD (496, 33)\n", (unsigned long long)f);
        inject_click(p, 496, 33);
        hc->stage = 54; hc->stage_frame = f;
    } else if (hc->stage == 54 && strcasecmp(p->top_gui_name, "ExperienceGui") == 0 && f >= hc->stage_frame + 15) {
        request_snap(hc, "experience_gui");
        fprintf(stderr, "[host] f=%llu on ExperienceGui! Closing (993, 32)\n", (unsigned long long)f);
        inject_click(p, 993, 32);
        hc->stage = 55; hc->stage_frame = f;
    } else if (hc->stage == 55 && strcmp(p->top_gui_name, "PlayGui") == 0 && f >= hc->stage_frame + 12) {
        fprintf(stderr, "[host] f=%llu selecting hero (F1) for active quest, then opening GameMenuGui\n",
                (unsigned long long)f);
        ww_inject_key(p, 0x70u /* VK_F1 */, true); ww_inject_key(p, 0x70u, false);
        hc->stage = 57; hc->stage_frame = f;
    } else if (hc->stage == 57 && strcmp(p->top_gui_name, "PlayGui") == 0 && f >= hc->stage_frame + 18) {
        fprintf(stderr, "[host] f=%llu opening GameMenuGui for Options & Trophies\n", (unsigned long long)f);
        ww_inject_key(p, 0x1Bu, true); ww_inject_key(p, 0x1Bu, false);
        hc->stage = 58; hc->stage_frame = f;
    } else if (hc->stage == 58 && strcasecmp(p->top_gui_name, "GameMenuGui") == 0 && f >= hc->stage_frame + 12) {
        fprintf(stderr, "[host] f=%llu clicking GameMenuGui Options (513, 481)\n", (unsigned long long)f);
        inject_click(p, 513, 481);
        hc->stage = 59; hc->stage_frame = f;
    } else if (hc->stage == 59 && strcasecmp(p->top_gui_name, "GameOptionsGui") == 0 && f >= hc->stage_frame + 15) {
        request_snap(hc, "options_gui");
        fprintf(stderr, "[host] f=%llu on GameOptionsGui! Clicking Okay (516, 556)\n", (unsigned long long)f);
        inject_click(p, 516, 556);
        hc->stage = 60; hc->stage_frame = f;
    } else if (hc->stage == 60 && strcasecmp(p->top_gui_name, "GameMenuGui") == 0 && f >= hc->stage_frame + 12) {
        fprintf(stderr, "[host] f=%llu clicking GameMenuGui Trophies (515, 402)\n", (unsigned long long)f);
        inject_click(p, 515, 402);
        hc->stage = 65; hc->stage_frame = f;
    } else if (hc->stage == 65 && (strcasecmp(p->top_gui_name, "BadgeSetGui1") == 0 || strcasecmp(p->top_gui_name, "BadgeGui") == 0) &&
               f >= hc->stage_frame + 15) {
        request_snap(hc, "badge_gui");
        fprintf(stderr, "[host] f=%llu on %s (Trophies)! Closing (992, 34)\n", (unsigned long long)f, p->top_gui_name);
        inject_click(p, 992, 34);
        hc->stage = 66; hc->stage_frame = f;
    } else if (hc->stage == 66 && strcasecmp(p->top_gui_name, "GameMenuGui") == 0 && f >= hc->stage_frame + 12) {
        fprintf(stderr, "[host] f=%llu clicking GameMenuGui Resume (515, 167)\n", (unsigned long long)f);
        inject_click(p, 515, 167);
        hc->stage = 11; hc->stage_frame = f;
    } else if (hc->stage == 15 && f >= hc->stage_frame + 12) {
        emit_ui_probe(hc, f);
        request_snap(hc, "gameplay_build");
        ww_inject_key(p, 'R', true);
        ww_inject_key(p, 'R', false);
        inject_rclick(p, 512, 384);
        hc->stage = 11; hc->stage_frame = f;
    } else if (hc->stage == 20 && f >= hc->stage_frame + 15) {
        hc->wide_1366_fov_deg = wwk_hooks_get_fov_deg(p);
        emit_ui_probe(hc, f);
        if (hc->last_fb_w == 1366 && hc->last_fb_h == 768) hc->saw_wide_1366 = true;
        request_snap(hc, "gameplay_wide_1366");
        fprintf(stderr, "[host] f=%llu toggling Full Wide -> 1600x768\n", (unsigned long long)f);
        atomic_store(&p->wide_game_w, 1600);
        hc->stage = 21; hc->stage_frame = f;
    } else if (hc->stage == 21 && f >= hc->stage_frame + 15) {
        emit_ui_probe(hc, f);
        if (hc->last_fb_w == 1600 && hc->last_fb_h == 768) hc->saw_wide_1600 = true;
        request_snap(hc, "gameplay_wide_1600");
        fprintf(stderr, "[host] f=%llu restoring Classic 4:3 -> 1024x768\n", (unsigned long long)f);
        atomic_store(&p->wide_game_w, 0);
        hc->stage = 22; hc->stage_frame = f;
    } else if (hc->stage == 22 && f >= hc->stage_frame + 15) {
        emit_ui_probe(hc, f);
        if (hc->last_fb_w == 1024 && hc->last_fb_h == 768) hc->saw_classic_restore = true;
        request_snap(hc, "gameplay_classic");
        hc->stage = 11; hc->stage_frame = f;
    } else if (hc->stage == 30) {
        // ESC inside PlayGui opens GameMenuGui -> click Quit (515, 561) -> opens GameQuitGui
        if (strcmp(p->top_gui_name, "GameMenuGui") == 0 && f >= hc->stage_frame + 12) {
            fprintf(stderr, "[host] f=%llu clicking GameMenuGui Quit (515, 561)\n", (unsigned long long)f);
            inject_click(p, 515, 561);
            hc->stage_frame = f;
        } else if (strcmp(p->top_gui_name, "GameQuitGui") == 0 && f >= hc->stage_frame + 10) {
            hc->saw_game_quit_dialog = true;
            request_snap(hc, "game_quit_dlg");
            fprintf(stderr, "[host] f=%llu clicking GameQuitGui Yes, Quit (341, 480)\n", (unsigned long long)f);
            inject_click(p, 341, 480);
            hc->stage = 31; hc->stage_frame = f;
        } else if (f >= hc->stage_frame + 40 && strcmp(p->top_gui_name, "PlayGui") == 0) {
            ww_inject_key(p, 0x1Bu, true);
            ww_inject_key(p, 0x1Bu, false);
            hc->stage_frame = f;
        }
    } else if (hc->stage == 31 && strcmp(p->top_gui_name, "MainMenuGui") == 0 && p->canvas_layers == 1 &&
               f >= hc->stage_frame + 25) {
        fprintf(stderr, "[host] f=%llu back on MainMenuGui! Clicking Exit (137, 697)\n", (unsigned long long)f);
        inject_click(p, 137, 697);
        hc->stage = 32; hc->stage_frame = f;
    } else if (hc->stage == 32 && strcmp(p->top_gui_name, "ExitGameGui") == 0 && f >= hc->stage_frame + 15) {
        hc->saw_exit_dialog = true;
        fprintf(stderr, "[host] f=%llu clicking ExitGameGui Yes (641, 491) (post-gameplay teardown!)\n",
                (unsigned long long)f);
        inject_click(p, 641, 491);
        hc->stage = 33; hc->stage_frame = f;
    } else if (hc->stage == 33 && f >= hc->stage_frame + 30 && !p->exited) {
        inject_click(p, 641, 491);
        hc->stage_frame = f;
    } else if (hc->stage == 11 && f >= hc->stage_frame + 10) {
        p->max_frames = (uint32_t)(f + 5);
        hc->stage = 99;
    }
}

static bool host_want_frame_readback(void* user, uint64_t f) {
    HostCtx* hc = (HostCtx*)user;
    if (hc->proc->headless_no_readback) return false;
    if (hc->want_snapshot_now) return true;
    if (f == 1 || f == 30 || f == 60 || f == hc->proc->max_frames) return true;
    if (hc->dump_every > 0 && (f % hc->dump_every) == 0) return true;
    return hc->nonblack_frames == 0;
}

static void on_host_present(void* user, const uint32_t* rgba, int w, int h) {
    HostCtx* hc = (HostCtx*)user;
    hc->last_fb_w = w;
    hc->last_fb_h = h;
    uint64_t now = host_mono_us();
    uint64_t f = hc->proc->frame_count;
    if (hc->t_first_frame_us == 0) hc->t_first_frame_us = now;
    hc->t_last_frame_us = now;

    if (hc->verify_audio) {
        float rms = wwk_al_mix_headless(hc->proc, 735u); // ~16.6ms @ 44.1kHz
        hc->last_audio_rms = rms;
        if (rms > hc->max_audio_rms) hc->max_audio_rms = rms;
    }

    uint64_t sum = 0;
    if (rgba) {
        for (int i = 0; i < w * h; i += 37) sum += (rgba[i] & 0x00FFFFFFu);
        if (sum > 0) hc->nonblack_frames++;
        hc->last_crc = (uint32_t)crc32(0L, (const Bytef*)rgba, (uInt)(w * h * 4));
    }

    bool should_dump = hc->dump_dir && rgba &&
        (hc->want_snapshot_now || f == 1 || f == 30 || f == 60 || f == hc->proc->max_frames ||
         (hc->dump_every > 0 && (f % hc->dump_every) == 0));
    if (should_dump) {
        char path[512];
        if (hc->want_snapshot_now && hc->snapshot_tag[0]) {
            snprintf(path, sizeof(path), "%s/frame_%04llu_%s.png", hc->dump_dir,
                     (unsigned long long)f, hc->snapshot_tag);
        } else {
            snprintf(path, sizeof(path), "%s/frame_%04llu.png", hc->dump_dir, (unsigned long long)f);
        }
        save_rgba_png(path, rgba, w, h);
        fprintf(stderr, "[host] Saved %s (%dx%d nonblack_sum=%llu crc=0x%08x)\n",
                path, w, h, (unsigned long long)sum, hc->last_crc);
    }
    hc->want_snapshot_now = false;
    hc->snapshot_tag[0] = '\0';

    step_automation(hc, f);
}

int main(int argc, char** argv) {
    const char* assets_dir = ".";
    const char* freelevels_dir = NULL;
    const char* image_path = "generated/exe/image.bin";
    const char* save_dir   = "./wwk_saves";
    const char* dump_dir   = NULL;
    const char* script_spec = NULL;
    uint32_t max_frames = 120;
    uint32_t dump_every = 0;
    unsigned alarm_sec = 0;
    uint64_t trace_at = 0;
    bool profile_gameplay = false, check_sandbox = false, clean_exit = false, post_gameplay_exit = false;
    bool save_load = false, quests_menus = false;
    bool verify_audio = false, no_readback = false;
    int wide_test_w = 0;
    bool trace_imports = false, trace_gl = false, trace_al = false, trace_vfs = false;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--assets") && i + 1 < argc) assets_dir = argv[++i];
        else if (!strcmp(argv[i], "--freelevels") && i + 1 < argc) freelevels_dir = argv[++i];
        else if (!strcmp(argv[i], "--image") && i + 1 < argc) image_path = argv[++i];
        else if (!strcmp(argv[i], "--save") && i + 1 < argc) save_dir = argv[++i];
        else if (!strcmp(argv[i], "--dump-png") && i + 1 < argc) dump_dir = argv[++i];
        else if (!strcmp(argv[i], "--dump-every") && i + 1 < argc) dump_every = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) max_frames = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--script") && i + 1 < argc) script_spec = argv[++i];
        else if (!strcmp(argv[i], "--trace-at") && i + 1 < argc) trace_at = (uint64_t)strtoull(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--alarm") && i + 1 < argc) alarm_sec = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--verify-audio")) verify_audio = true;
        else if (!strcmp(argv[i], "--profile-gameplay") || !strcmp(argv[i], "--click-new")) profile_gameplay = true;
        else if (!strcmp(argv[i], "--wide") && i + 1 < argc) { wide_test_w = atoi(argv[++i]); profile_gameplay = true; }
        else if (!strcmp(argv[i], "--post-gameplay-exit")) post_gameplay_exit = true;
        else if (!strcmp(argv[i], "--save-load")) save_load = true;
        else if (!strcmp(argv[i], "--quests-menus")) quests_menus = true;
        else if (!strcmp(argv[i], "--sandbox")) check_sandbox = true;
        else if (!strcmp(argv[i], "--clean-exit")) clean_exit = true;
        else if (!strcmp(argv[i], "--no-readback")) no_readback = true;
        else if (!strcmp(argv[i], "--trace-imports")) trace_imports = true;
        else if (!strcmp(argv[i], "--trace-gl")) trace_gl = true;
        else if (!strcmp(argv[i], "--trace-al")) trace_al = true;
        else if (!strcmp(argv[i], "--trace-vfs")) trace_vfs = true;
        else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    if (dump_dir) mkdir_p(dump_dir);
    if (save_dir) mkdir_p(save_dir);
    if (check_sandbox) seed_sandbox_unlocked_profile(save_dir);

    FILE* f = fopen(image_path, "rb");
    if (!f) { fprintf(stderr, "Cannot open %s\n", image_path); return 1; }
    fseek(f, 0, SEEK_END);
    size_t img_sz = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t* img_buf = (uint8_t*)malloc(img_sz);
    if (!img_buf || fread(img_buf, 1, img_sz, f) != img_sz) { fprintf(stderr, "Read error\n"); return 1; }
    fclose(f);

    uint8_t* arena = (uint8_t*)mmap(NULL, 1ull << 32, PROT_NONE,
                                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (arena == MAP_FAILED) { perror("mmap 4GB arena"); return 1; }

    WWProcess* proc = (WWProcess*)calloc(1, sizeof(WWProcess));
    g_crash_proc = proc;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_crash_sig;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGALRM, &sa, NULL);
    if (alarm_sec > 0) alarm(alarm_sec);
    else if (getenv("WW_ALARM_SEC")) alarm((unsigned)atoi(getenv("WW_ALARM_SEC")));

    if (!ww_process_init(proc, arena, assets_dir, save_dir, NULL)) {
        fprintf(stderr, "ww_process_init failed\n");
        return 1;
    }
    proc->headless_fast = true;
    proc->headless_no_readback = no_readback;
    proc->max_frames = max_frames;
    if (trace_imports) proc->trace_imports = true;
    if (trace_gl) proc->trace_gl = true;
    if (trace_al) proc->trace_al = true;
    if (trace_vfs) proc->trace_vfs = true;
    if (freelevels_dir) ww_vfs_mount_freelevels(proc, freelevels_dir);

    if (!ww_process_load_image(proc, img_buf, img_sz)) {
        fprintf(stderr, "ww_process_load_image failed\n");
        return 1;
    }
    free(img_buf);

    HostCtx hc;
    memset(&hc, 0, sizeof(hc));
    hc.proc = proc;
    hc.dump_dir = dump_dir;
    hc.save_dir = save_dir;
    hc.dump_every = dump_every;
    hc.profile_gameplay = profile_gameplay;
    hc.check_sandbox = check_sandbox;
    hc.clean_exit = clean_exit;
    hc.post_gameplay_exit = post_gameplay_exit;
    hc.save_load = save_load;
    hc.quests_menus = quests_menus;
    hc.verify_audio = verify_audio;
    hc.wide_test_w = wide_test_w;
    hc.trace_at = trace_at;
    if (script_spec) parse_script(&hc, script_spec);
    proc->on_present = on_host_present;
    proc->want_readback = host_want_frame_readback;
    proc->cb_user = &hc;

    const char* mode_name =
        clean_exit ? "clean_exit" :
        post_gameplay_exit ? "post_gameplay_exit" :
        save_load ? "save_load" :
        quests_menus ? "quests_menus" :
        check_sandbox ? "sandbox" :
        wide_test_w > 1024 ? "widescreen_toggle" :
        profile_gameplay ? "profile_gameplay" :
        script_spec ? "script" : "boot_and_render";
    fprintf(stderr, "[host] Booting Westward Kingdoms from OEP (max_frames=%u mode=%s verify_audio=%d)...\n",
            max_frames, mode_name, (int)verify_audio);

    uint64_t t0 = host_mono_us();
    int rc = ww_process_run(proc);
    uint64_t t1 = host_mono_us();

    double total_ms = (double)(t1 - t0) / 1000.0;
    double render_ms = (hc.t_last_frame_us > hc.t_first_frame_us && proc->frame_count > 1)
        ? ((double)(hc.t_last_frame_us - hc.t_first_frame_us) / 1000.0) / (double)(proc->frame_count - 1)
        : 0.0;
    fprintf(stderr,
            "[host] Exit rc=%d exited=%d frames=%llu nonblack=%llu crc=0x%08x total=%.1fms avg_frame=%.2fms (%.1f FPS) "
            "menu=%d ime=%d ime_ok=%d sandbox=%d in_game=%d wide1366=%d wide1600=%d restore=%d "
            "fov=%.1f->%.1f game_quit=%d exit_dlg=%d save=%d/%d load=%d/%d cont=%d "
            "quest_dlg=%d quests=%d xp=%d help=%d opts=%d badges=%d max_audio_rms=%.4f err='%s'\n",
            rc, (int)proc->exited, (unsigned long long)proc->frame_count, (unsigned long long)hc.nonblack_frames,
            hc.last_crc, total_ms, render_ms, render_ms > 0.01 ? (1000.0 / render_ms) : 0.0,
            (int)hc.saw_main_menu, (int)hc.saw_ime_visible, (int)hc.saw_ime_text_ok,
            (int)hc.saw_sandbox_gui, (int)hc.saw_in_game,
            (int)hc.saw_wide_1366, (int)hc.saw_wide_1600, (int)hc.saw_classic_restore,
            hc.base_fov_deg, hc.wide_1366_fov_deg,
            (int)hc.saw_game_quit_dialog, (int)hc.saw_exit_dialog,
            (int)hc.saw_save_gui, (int)hc.saw_save_done, (int)hc.saw_load_gui, (int)hc.saw_load_done,
            (int)hc.saw_continue_done,
            (int)hc.saw_quest_dialog, (int)hc.saw_quest_screen,
            (int)hc.saw_xp_gui, (int)hc.saw_help_gui, (int)hc.saw_options_gui, (int)hc.saw_badge_gui,
            hc.max_audio_rms, proc->last_error);

    bool pass = (rc == 0 && proc->last_error[0] == '\0');
    if (verify_audio) {
        pass = pass && (hc.max_audio_rms > 0.001f);
    }
    if (clean_exit) {
        pass = pass && proc->exited && hc.saw_main_menu && hc.saw_exit_dialog && proc->frame_count < max_frames;
    } else if (post_gameplay_exit) {
        pass = pass && proc->exited && hc.saw_main_menu && hc.saw_in_game &&
               hc.saw_game_quit_dialog && hc.saw_exit_dialog && proc->frame_count < max_frames;
    } else if (save_load) {
        pass = pass && hc.saw_main_menu && hc.saw_in_game &&
               hc.saw_save_gui && hc.saw_save_done &&
               hc.saw_load_gui && hc.saw_load_done && hc.saw_continue_done;
    } else if (quests_menus) {
        pass = pass && hc.saw_main_menu && hc.saw_in_game &&
               hc.saw_help_gui && hc.saw_quest_dialog && hc.saw_quest_screen &&
               hc.saw_xp_gui && hc.saw_options_gui && hc.saw_badge_gui;
    } else if (check_sandbox) {
        pass = pass && hc.saw_main_menu && hc.saw_sandbox_gui && hc.saw_in_game;
    } else if (wide_test_w > 1024) {
        pass = pass && hc.saw_main_menu && hc.saw_in_game &&
               hc.saw_wide_1366 && hc.saw_wide_1600 && hc.saw_classic_restore &&
               (hc.wide_1366_fov_deg > hc.base_fov_deg * 1.25f);
    } else if (profile_gameplay) {
        pass = pass && hc.saw_main_menu && hc.saw_ime_visible && hc.saw_ime_text_ok && hc.saw_in_game;
    } else {
        pass = pass && proc->frame_count >= max_frames && (no_readback || hc.nonblack_frames > 0);
    }

    ww_process_shutdown(proc);
    free(proc);
    munmap(arena, 1ull << 32);
    return pass ? 0 : 1;
}
