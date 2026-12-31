#define _GNU_SOURCE
#include "wwk_host.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef WW_ANDROID_APP
#include <android/asset_manager.h>
#include <android/log.h>
#define VFS_LOG(...) __android_log_print(ANDROID_LOG_INFO, "WWKVfs", __VA_ARGS__)
#else
#define VFS_LOG(...) ((void)0)
#endif

static bool vfs_mkdir_p(const char* path) {
    if (!path || !path[0]) return false;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char* s = tmp + 1; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
            *s = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
    struct stat st;
    return stat(tmp, &st) == 0 && S_ISDIR(st.st_mode);
}

static void str_to_lower(const char* src, char* dst, size_t cap) {
    size_t i = 0;
    for (; src[i] && i + 1 < cap; i++) dst[i] = (char)tolower((unsigned char)src[i]);
    dst[i] = '\0';
}

typedef struct {
    uint8_t* buf;
    const uint8_t* ro_buf;
#ifdef WW_ANDROID_APP
    AAsset* asset;
#endif
    size_t size;
    size_t pos;
} WWMemCookie;

#if defined(__ANDROID__) || defined(__BIONIC__)
static int mem_read_fn(void* cookie, char* dst, int n) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
    if (n <= 0 || mc->pos >= mc->size) return 0;
    size_t avail = mc->size - mc->pos;
    if ((size_t)n > avail) n = (int)avail;
    const uint8_t* src = mc->ro_buf ? mc->ro_buf : mc->buf;
    if (src) {
        memcpy(dst, src + mc->pos, (size_t)n);
        mc->pos += (size_t)n;
        return n;
    }
#ifdef WW_ANDROID_APP
    if (mc->asset) {
        int r = AAsset_read(mc->asset, dst, (size_t)n);
        if (r > 0) mc->pos += (size_t)r;
        return r > 0 ? r : 0;
    }
#endif
    return 0;
}
static fpos_t mem_seek_fn(void* cookie, fpos_t off, int whence) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
    int64_t np = 0;
    if (whence == SEEK_SET) np = (int64_t)off;
    else if (whence == SEEK_CUR) np = (int64_t)mc->pos + (int64_t)off;
    else if (whence == SEEK_END) np = (int64_t)mc->size + (int64_t)off;
    else return -1;
    if (np < 0) np = 0;
    if ((size_t)np > mc->size) np = (int64_t)mc->size;
#ifdef WW_ANDROID_APP
    if (!mc->ro_buf && !mc->buf && mc->asset) {
        off64_t r = AAsset_seek64(mc->asset, (off64_t)np, SEEK_SET);
        if (r < 0) return -1;
        mc->pos = (size_t)r;
        return (fpos_t)mc->pos;
    }
#endif
    mc->pos = (size_t)np;
    return (fpos_t)mc->pos;
}
static int mem_close_fn(void* cookie) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
#ifdef WW_ANDROID_APP
    if (mc->asset) AAsset_close(mc->asset);
#endif
    free(mc->buf);
    free(mc);
    return 0;
}
static FILE* vfs_open_mem_buf(uint8_t* buf, size_t size) {
    WWMemCookie* mc = (WWMemCookie*)calloc(1, sizeof(WWMemCookie));
    if (!mc) { free(buf); return NULL; }
    mc->buf = buf;
    mc->size = size;
    FILE* f = funopen(mc, mem_read_fn, NULL, mem_seek_fn, mem_close_fn);
    if (!f) { free(buf); free(mc); }
    return f;
}
#ifdef WW_ANDROID_APP
static FILE* vfs_open_android_asset(AAsset* asset, size_t size) {
    WWMemCookie* mc = (WWMemCookie*)calloc(1, sizeof(WWMemCookie));
    if (!mc) { AAsset_close(asset); return NULL; }
    mc->asset = asset;
    // Zero-copy mmap pointer directly into uncompressed APK asset (noCompress)!
    mc->ro_buf = (const uint8_t*)AAsset_getBuffer(asset);
    mc->size = size;
    FILE* f = funopen(mc, mem_read_fn, NULL, mem_seek_fn, mem_close_fn);
    if (!f) { AAsset_close(asset); free(mc); }
    return f;
}
#endif
#else
static ssize_t mem_read_fn(void* cookie, char* dst, size_t n) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
    if (mc->pos >= mc->size) return 0;
    size_t avail = mc->size - mc->pos;
    if (n > avail) n = avail;
    memcpy(dst, mc->buf + mc->pos, n);
    mc->pos += n;
    return (ssize_t)n;
}
static int mem_seek_fn(void* cookie, off64_t* off, int whence) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
    int64_t np = 0;
    if (whence == SEEK_SET) np = (int64_t)(*off);
    else if (whence == SEEK_CUR) np = (int64_t)mc->pos + (int64_t)(*off);
    else if (whence == SEEK_END) np = (int64_t)mc->size + (int64_t)(*off);
    else return -1;
    if (np < 0) np = 0;
    if ((size_t)np > mc->size) np = (int64_t)mc->size;
    mc->pos = (size_t)np;
    *off = (off64_t)mc->pos;
    return 0;
}
static int mem_close_fn(void* cookie) {
    WWMemCookie* mc = (WWMemCookie*)cookie;
    free(mc->buf);
    free(mc);
    return 0;
}
static FILE* vfs_open_mem_buf(uint8_t* buf, size_t size) {
    WWMemCookie* mc = (WWMemCookie*)calloc(1, sizeof(WWMemCookie));
    if (!mc) { free(buf); return NULL; }
    mc->buf = buf;
    mc->size = size;
    cookie_io_functions_t funcs = { mem_read_fn, NULL, mem_seek_fn, mem_close_fn };
    FILE* f = fopencookie(mc, "rb", funcs);
    if (!f) { free(buf); free(mc); }
    return f;
}
#endif

typedef struct {
    char* key_lower;
    char* real_path;
    bool is_dir;
    uint32_t size;
} WWVfsEntry;

typedef struct {
    WWVfsEntry* entries;
    size_t count;
    size_t cap;
    // In-memory index of save_dir contents (eliminates per-lookup opendir/stat flash storm!)
    WWVfsEntry* save_entries;
    size_t save_count;
    size_t save_cap;
    bool save_dirty;
} WWVfsIndex;

static void vfs_free_list(WWVfsEntry* arr, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(arr[i].key_lower);
        free(arr[i].real_path);
    }
    free(arr);
}

static void vfs_list_add(WWVfsEntry** entries, size_t* count, size_t* cap,
                         const char* rel, const char* real_path, bool is_dir, uint32_t size) {
    char low[512];
    str_to_lower(rel, low, sizeof(low));
    for (size_t i = 0; i < *count; i++) {
        if (strcmp((*entries)[i].key_lower, low) == 0) {
            if (!is_dir && (*entries)[i].is_dir) continue;
            free((*entries)[i].real_path);
            (*entries)[i].real_path = strdup(real_path);
            (*entries)[i].is_dir = is_dir;
            (*entries)[i].size = size;
            return;
        }
    }
    if (*count == *cap) {
        size_t ncap = *cap ? (*cap) * 2 : 64;
        *entries = (WWVfsEntry*)realloc(*entries, ncap * sizeof(WWVfsEntry));
        *cap = ncap;
    }
    (*entries)[*count].key_lower = strdup(low);
    (*entries)[*count].real_path = strdup(real_path);
    (*entries)[*count].is_dir = is_dir;
    (*entries)[*count].size = size;
    (*count)++;
}

static void vfs_index_add(WWVfsIndex* idx, const char* rel, const char* real_path, bool is_dir, uint32_t size) {
    vfs_list_add(&idx->entries, &idx->count, &idx->cap, rel, real_path, is_dir, size);
}

static void vfs_scan_save_dir_rec(WWVfsIndex* idx, const char* base_dir, const char* rel_prefix) {
    char dir_path[1024];
    if (rel_prefix[0]) snprintf(dir_path, sizeof(dir_path), "%s/%s", base_dir, rel_prefix);
    else snprintf(dir_path, sizeof(dir_path), "%s", base_dir);
    DIR* d = opendir(dir_path);
    if (!d) return;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char full[1024], rel[512];
        snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
        if (rel_prefix[0]) snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, de->d_name);
        else snprintf(rel, sizeof(rel), "%s", de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            vfs_list_add(&idx->save_entries, &idx->save_count, &idx->save_cap, rel, full, true, 0);
            vfs_scan_save_dir_rec(idx, base_dir, rel);
        } else {
            vfs_list_add(&idx->save_entries, &idx->save_count, &idx->save_cap, rel, full, false, (uint32_t)st.st_size);
        }
    }
    closedir(d);
}

static void vfs_ensure_parent_dirs(WWVfsIndex* idx, const char* rel) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", rel);
    for (char* s = tmp; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            if (tmp[0]) vfs_index_add(idx, tmp, tmp, true, 0);
            *s = '/';
        }
    }
}

static void vfs_scan_host_dir(WWVfsIndex* idx, const char* base_dir, const char* rel_prefix) {
    char dir_path[1024];
    if (rel_prefix[0]) snprintf(dir_path, sizeof(dir_path), "%s/%s", base_dir, rel_prefix);
    else snprintf(dir_path, sizeof(dir_path), "%s", base_dir);
    DIR* d = opendir(dir_path);
    if (!d) return;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char full[1024], rel[512];
        snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name);
        if (rel_prefix[0]) snprintf(rel, sizeof(rel), "%s/%s", rel_prefix, de->d_name);
        else snprintf(rel, sizeof(rel), "%s", de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            vfs_index_add(idx, rel, full, true, 0);
            vfs_scan_host_dir(idx, base_dir, rel);
        } else {
            vfs_index_add(idx, rel, full, false, (uint32_t)st.st_size);
        }
    }
    closedir(d);
}

static int vfs_entry_cmp(const void* a, const void* b) {
    return strcmp(((const WWVfsEntry*)a)->key_lower, ((const WWVfsEntry*)b)->key_lower);
}

static const WWVfsEntry* vfs_find_in_list(const WWVfsEntry* arr, size_t count, const char* rel_lower) {
    if (!arr || !count) return NULL;
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(arr[mid].key_lower, rel_lower);
        if (c == 0) return &arr[mid];
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

static const WWVfsEntry* vfs_find_entry(const WWVfsIndex* idx, const char* rel_lower) {
    if (!idx) return NULL;
    return vfs_find_in_list(idx->entries, idx->count, rel_lower);
}

static void vfs_refresh_save_index(WWProcess* p, WWVfsIndex* idx) {
    if (!idx || !p->save_dir[0]) return;
    vfs_free_list(idx->save_entries, idx->save_count);
    idx->save_entries = NULL;
    idx->save_count = 0;
    idx->save_cap = 0;
    vfs_scan_save_dir_rec(idx, p->save_dir, "");
    if (idx->save_count > 1) qsort(idx->save_entries, idx->save_count, sizeof(WWVfsEntry), vfs_entry_cmp);
    idx->save_dirty = false;
}

static const WWVfsEntry* vfs_find_save_entry(WWProcess* p, const char* rel_lower) {
    WWVfsIndex* idx = (WWVfsIndex*)p->vfs_index;
    if (!idx || !p->save_dir[0]) return NULL;
    if (idx->save_dirty) vfs_refresh_save_index(p, idx);
    return vfs_find_in_list(idx->save_entries, idx->save_count, rel_lower);
}

static inline void vfs_mark_save_dirty(WWProcess* p) {
    WWVfsIndex* idx = (WWVfsIndex*)p->vfs_index;
    if (idx) idx->save_dirty = true;
}

static bool vfs_normalize_path(const WWProcess* p, const char* win_path, char* out_rel, size_t cap, bool* out_is_save) {
    *out_is_save = false;
    if (!win_path || !win_path[0]) { out_rel[0] = '\0'; return false; }

    char norm[1024];
    size_t j = 0;
    for (size_t i = 0; win_path[i] && j + 1 < sizeof(norm); i++) {
        char ch = win_path[i];
        if (ch == '\\') ch = '/';
        if (ch == '/' && j > 0 && norm[j - 1] == '/') continue;
        norm[j++] = ch;
    }
    norm[j] = '\0';

    const char* s = norm;
    if (isalpha((unsigned char)s[0]) && s[1] == ':') {
        s += 2;
        if (*s == '/') s++;
    }
    bool is_download = false;
    if (strncasecmp(s, "WestwardKingdomsDownload/", sizeof("WestwardKingdomsDownload/") - 1) == 0) {
        is_download = true; s += sizeof("WestwardKingdomsDownload/") - 1;
    } else if (strcasecmp(s, "WestwardKingdomsDownload") == 0) {
        is_download = true; s += sizeof("WestwardKingdomsDownload") - 1;
    } else if (strncasecmp(s, "WestwardKingdomsSave/", sizeof("WestwardKingdomsSave/") - 1) == 0) {
        *out_is_save = true; s += sizeof("WestwardKingdomsSave/") - 1;
    } else if (strcasecmp(s, "WestwardKingdomsSave") == 0) {
        *out_is_save = true; s += sizeof("WestwardKingdomsSave") - 1;
    } else if (strncasecmp(s, "WestwardKingdoms/", sizeof("WestwardKingdoms/") - 1) == 0) {
        s += sizeof("WestwardKingdoms/") - 1;
    } else if (strcasecmp(s, "WestwardKingdoms") == 0) {
        s += sizeof("WestwardKingdoms") - 1;
    } else if (strncasecmp(s, "WestwardSave/", sizeof("WestwardSave/") - 1) == 0) {
        *out_is_save = true; s += sizeof("WestwardSave/") - 1;
    } else if (strncasecmp(s, "Westward/", sizeof("Westward/") - 1) == 0) {
        s += sizeof("Westward/") - 1;
    } else if (p->assets_dir[0] && strncasecmp(norm, p->assets_dir, strlen(p->assets_dir)) == 0) {
        s = norm + strlen(p->assets_dir);
        if (*s == '/') s++;
    } else if (p->save_dir[0] && strncasecmp(norm, p->save_dir, strlen(p->save_dir)) == 0) {
        *out_is_save = true;
        s = norm + strlen(p->save_dir);
        if (*s == '/') s++;
    }

    while (*s == '/') s++;
    while (s[0] == '.' && s[1] == '/') s += 2;
    if (is_download) {
        if (s[0]) snprintf(out_rel, cap, "downloads/%s", s);
        else snprintf(out_rel, cap, "downloads");
    } else {
        if (strncasecmp(s, "Sandlot Games/Westward Kingdoms", sizeof("Sandlot Games/Westward Kingdoms") - 1) == 0) {
            *out_is_save = true;
        }
        snprintf(out_rel, cap, "%s", s);
    }
    size_t len = strlen(out_rel);
    while (len > 0 && out_rel[len - 1] == '/') out_rel[--len] = '\0';
    return true;
}

// Mount the official Sandlot Westward Kingdoms Free Sandbox levels natively into $DownloadPath:
//   <level>/$0/* -> downloads/Sandlot Games/Westward Kingdoms/<file> (main.cs.dso)
//   <level>/$1/* -> downloads/Sandlot Games/Westward Kingdoms/Sandbox/<file>
static void vfs_scan_freelevels(WWVfsIndex* idx, const char* fl_dir) {
    DIR* top = opendir(fl_dir);
    if (!top) return;
    struct dirent* de;
    int mounted = 0;
    while ((de = readdir(top)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char sub0[1024], sub1[1024];
        snprintf(sub0, sizeof(sub0), "%s/%s/$0", fl_dir, de->d_name);
        snprintf(sub1, sizeof(sub1), "%s/%s/$1", fl_dir, de->d_name);

        DIR* d0 = opendir(sub0);
        if (d0) {
            struct dirent* f;
            while ((f = readdir(d0)) != NULL) {
                if (f->d_name[0] == '.') continue;
                char full[1024], rel[512];
                snprintf(full, sizeof(full), "%s/%s", sub0, f->d_name);
                struct stat st;
                if (stat(full, &st) == 0 && !S_ISDIR(st.st_mode)) {
                    snprintf(rel, sizeof(rel), "downloads/Sandlot Games/Westward Kingdoms/%s", f->d_name);
                    vfs_ensure_parent_dirs(idx, rel);
                    vfs_index_add(idx, rel, full, false, (uint32_t)st.st_size);
                    mounted++;
                }
            }
            closedir(d0);
        }

        DIR* d1 = opendir(sub1);
        if (d1) {
            struct dirent* f;
            while ((f = readdir(d1)) != NULL) {
                if (f->d_name[0] == '.') continue;
                char full[1024], rel[512];
                snprintf(full, sizeof(full), "%s/%s", sub1, f->d_name);
                struct stat st;
                if (stat(full, &st) == 0 && !S_ISDIR(st.st_mode)) {
                    snprintf(rel, sizeof(rel), "downloads/Sandlot Games/Westward Kingdoms/Sandbox/%s", f->d_name);
                    vfs_ensure_parent_dirs(idx, rel);
                    vfs_index_add(idx, rel, full, false, (uint32_t)st.st_size);
                    mounted++;
                }
            }
            closedir(d1);
        }
    }
    closedir(top);
    if (mounted > 0) {
        VFS_LOG("Mounted %d official WWK free Sandbox level files from %s", mounted, fl_dir);
    }
}

void ww_vfs_mount_freelevels(WWProcess* p, const char* freelevels_dir) {
    if (!p || !p->vfs_index || !freelevels_dir || !freelevels_dir[0]) return;
    snprintf(p->freelevels_dir, sizeof(p->freelevels_dir), "%s", freelevels_dir);
    WWVfsIndex* idx = (WWVfsIndex*)p->vfs_index;
    vfs_scan_freelevels(idx, freelevels_dir);
    if (idx->count > 1) qsort(idx->entries, idx->count, sizeof(WWVfsEntry), vfs_entry_cmp);
}

bool ww_vfs_init(WWProcess* p) {
    WWVfsIndex* idx = (WWVfsIndex*)calloc(1, sizeof(WWVfsIndex));
    if (!idx) return false;
    if (p->save_dir[0] && !vfs_mkdir_p(p->save_dir)) {
        fprintf(stderr, "[WWKVfs] ERROR: cannot create writable save_dir '%s'\n", p->save_dir);
        free(idx);
        return false;
    }

#ifdef WW_ANDROID_APP
    if (p->android_asset_mgr) {
        AAssetManager* mgr = (AAssetManager*)p->android_asset_mgr;
        AAsset* di = AAssetManager_open(mgr, "wwk/dir_index.txt", AASSET_MODE_BUFFER);
        if (di) {
            size_t sz = (size_t)AAsset_getLength(di);
            char* buf = (char*)malloc(sz + 1);
            if (buf) {
                AAsset_read(di, buf, sz);
                buf[sz] = '\0';
                char* line = buf;
                while (line && *line) {
                    char* nl = strchr(line, '\n');
                    if (nl) *nl = '\0';
                    if (line[0] == 'F' && line[1] == '\t') {
                        char* t1 = line + 2;
                        char* t2 = strchr(t1, '\t');
                        if (t2) {
                            *t2 = '\0';
                            char* fname = t2 + 1;
                            char* t3 = strchr(fname, '\t');
                            uint32_t fsz = 0;
                            if (t3) { *t3 = '\0'; fsz = (uint32_t)strtoul(t3 + 1, NULL, 10); }
                            char rel[512], asset_p[512];
                            if (t1[0]) {
                                snprintf(rel, sizeof(rel), "%s/%s", t1, fname);
                                snprintf(asset_p, sizeof(asset_p), "wwk/assets/%s/%s", t1, fname);
                            } else {
                                snprintf(rel, sizeof(rel), "%s", fname);
                                snprintf(asset_p, sizeof(asset_p), "wwk/assets/%s", fname);
                            }
                            vfs_ensure_parent_dirs(idx, rel);
                            vfs_index_add(idx, rel, asset_p, false, fsz);
                        }
                    } else if (line[0] == 'D' && line[1] == '\t') {
                        char* drel = line + 2;
                        vfs_index_add(idx, drel, drel, true, 0);
                    }
                    line = nl ? nl + 1 : NULL;
                }
                free(buf);
            }
            AAsset_close(di);
        }
    }
#endif
    if (p->assets_dir[0] && idx->count == 0) {
        vfs_scan_host_dir(idx, p->assets_dir, "");
        // Auto-detect sibling freelevels/ directory if present next to retail folder
        char sib[1024];
        snprintf(sib, sizeof(sib), "%s/../freelevels", p->assets_dir);
        struct stat st;
        if (stat(sib, &st) == 0 && S_ISDIR(st.st_mode)) {
            vfs_scan_freelevels(idx, sib);
        }
    }
    if (idx->count > 1) qsort(idx->entries, idx->count, sizeof(WWVfsEntry), vfs_entry_cmp);
    idx->save_dirty = true;
    p->vfs_index = idx;
    vfs_refresh_save_index(p, idx);
    VFS_LOG("Indexed %zu VFS entries + %zu save entries (assets=%s, save=%s)",
            idx->count, idx->save_count, p->assets_dir, p->save_dir);
    return true;
}

void ww_vfs_shutdown(WWProcess* p) {
    WWVfsIndex* idx = (WWVfsIndex*)p->vfs_index;
    if (!idx) return;
    vfs_free_list(idx->entries, idx->count);
    vfs_free_list(idx->save_entries, idx->save_count);
    free(idx);
    p->vfs_index = NULL;
}

void ww_vfs_resolve_writable(WWProcess* p, const char* win_path, char* out, size_t cap) {
    char rel[512];
    bool is_save = false;
    vfs_normalize_path(p, win_path, rel, sizeof(rel), &is_save);
    if (rel[0]) snprintf(out, cap, "%s/%s", p->save_dir, rel);
    else snprintf(out, cap, "%s", p->save_dir);
}

static bool vfs_find_in_save_ci(const char* save_dir, const char* rel, char* out, size_t cap) {
    snprintf(out, cap, "%s/%s", save_dir, rel);
    struct stat st;
    if (stat(out, &st) == 0) return true;
    char cur[1024];
    snprintf(cur, sizeof(cur), "%s", save_dir);
    char copy[512];
    snprintf(copy, sizeof(copy), "%s", rel);
    char* tok = copy;
    while (tok && *tok) {
        char* slash = strchr(tok, '/');
        if (slash) *slash = '\0';
        DIR* d = opendir(cur);
        if (!d) return false;
        struct dirent* de;
        bool matched = false;
        while ((de = readdir(d)) != NULL) {
            if (strcasecmp(de->d_name, tok) == 0) {
                size_t cl = strlen(cur);
                snprintf(cur + cl, sizeof(cur) - cl, "/%s", de->d_name);
                matched = true;
                break;
            }
        }
        closedir(d);
        if (!matched) return false;
        tok = slash ? slash + 1 : NULL;
    }
    snprintf(out, cap, "%s", cur);
    return stat(out, &st) == 0;
}

FILE* ww_vfs_open_read(WWProcess* p, const char* win_path, size_t* out_size) {
    if (out_size) *out_size = 0;
    char rel[512];
    bool is_save = false;
    if (!vfs_normalize_path(p, win_path, rel, sizeof(rel), &is_save)) return NULL;

    char low[512];
    str_to_lower(rel, low, sizeof(low));

    // 1. Check in-memory save_dir index first (O(log N) RAM, zero flash opendir/stat syscalls!)
    if (rel[0]) {
        const WWVfsEntry* se = vfs_find_save_entry(p, low);
        if (se && !se->is_dir) {
            FILE* f = fopen(se->real_path, "rb");
            if (f) {
                if (out_size) {
                    fseek(f, 0, SEEK_END);
                    long sz = ftell(f);
                    fseek(f, 0, SEEK_SET);
                    *out_size = sz > 0 ? (size_t)sz : 0;
                }
                atomic_fetch_add(&p->vfs_io_ops, 1);
                return f;
            }
        }
    }

    // 2. Look up in indexed read-only game assets (case-insensitive)
    const WWVfsEntry* e = vfs_find_entry((const WWVfsIndex*)p->vfs_index, low);
    if (p->trace_vfs) {
        fprintf(stderr, "[VFS] open_read('%s') -> rel='%s' %s (sz=%u)\n",
                win_path, rel, (e && !e->is_dir) ? e->real_path : "NOT_FOUND", e ? e->size : 0u);
    }
    if (!e || e->is_dir) return NULL;
    atomic_fetch_add(&p->boot_assets_loaded, 1);
    atomic_fetch_add(&p->vfs_io_ops, 1);

#ifdef WW_ANDROID_APP
    if (p->android_asset_mgr && strncmp(e->real_path, "wwk/", 4) == 0) {
        AAsset* a = AAssetManager_open((AAssetManager*)p->android_asset_mgr, e->real_path, AASSET_MODE_RANDOM);
        if (!a) return NULL;
        size_t sz = (size_t)AAsset_getLength64(a);
        if (out_size) *out_size = sz;
        return vfs_open_android_asset(a, sz);
    }
#endif
    FILE* f = fopen(e->real_path, "rb");
    if (f && out_size) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        *out_size = sz > 0 ? (size_t)sz : 0;
    }
    return f;
}

FILE* ww_vfs_open_write(WWProcess* p, const char* win_path, bool create_always, bool append) {
    char host[1024];
    ww_vfs_resolve_writable(p, win_path, host, sizeof(host));
    char* slash = strrchr(host, '/');
    if (slash) {
        *slash = '\0';
        if (!vfs_mkdir_p(host)) return NULL;
        *slash = '/';
    }
    vfs_mark_save_dirty(p);
    if (append) return fopen(host, "a+b");
    if (create_always) return fopen(host, "w+b");
    FILE* f = fopen(host, "r+b");
    if (!f) f = fopen(host, "w+b");
    return f;
}

bool ww_vfs_read_all(WWProcess* p, const char* win_path, uint8_t** out_buf, size_t* out_size) {
    *out_buf = NULL;
    *out_size = 0;
    size_t sz = 0;
    FILE* f = ww_vfs_open_read(p, win_path, &sz);
    if (!f) return false;
    uint8_t* buf = (uint8_t*)malloc(sz ? sz : 1);
    if (!buf) { fclose(f); return false; }
    size_t got = sz ? fread(buf, 1, sz, f) : 0;
    fclose(f);
    *out_buf = buf;
    *out_size = got;
    return true;
}

bool ww_vfs_exists(WWProcess* p, const char* win_path, bool* is_dir) {
    if (is_dir) *is_dir = false;
    char rel[512];
    bool is_save = false;
    if (!vfs_normalize_path(p, win_path, rel, sizeof(rel), &is_save)) return false;
    if (!rel[0]) {
        if (is_dir) *is_dir = true;
        return true;
    }
    char low[512];
    str_to_lower(rel, low, sizeof(low));
    const WWVfsEntry* se = vfs_find_save_entry(p, low);
    if (se) {
        if (is_dir) *is_dir = se->is_dir;
        return true;
    }
    const WWVfsEntry* e = vfs_find_entry((const WWVfsIndex*)p->vfs_index, low);
    if (e) {
        if (is_dir) *is_dir = e->is_dir;
        return true;
    }
    return false;
}

bool ww_vfs_mkdir(WWProcess* p, const char* win_path) {
    char host[1024];
    ww_vfs_resolve_writable(p, win_path, host, sizeof(host));
    bool ok = vfs_mkdir_p(host);
    if (ok) vfs_mark_save_dirty(p);
    return ok;
}

bool ww_vfs_delete(WWProcess* p, const char* win_path) {
    char host[1024];
    ww_vfs_resolve_writable(p, win_path, host, sizeof(host));
    bool ok = (unlink(host) == 0 || rmdir(host) == 0);
    if (ok) vfs_mark_save_dirty(p);
    return ok;
}

bool ww_vfs_move(WWProcess* p, const char* src_win, const char* dst_win) {
    char src[1024], dst[1024];
    ww_vfs_resolve_writable(p, src_win, src, sizeof(src));
    ww_vfs_resolve_writable(p, dst_win, dst, sizeof(dst));
    bool ok = (rename(src, dst) == 0);
    if (ok) vfs_mark_save_dirty(p);
    return ok;
}

bool ww_vfs_copy(WWProcess* p, const char* src_win, const char* dst_win) {
    uint8_t* buf = NULL;
    size_t sz = 0;
    if (!ww_vfs_read_all(p, src_win, &buf, &sz)) return false;
    FILE* out = ww_vfs_open_write(p, dst_win, true, false);
    if (!out) { free(buf); return false; }
    bool ok = (sz == 0) || (fwrite(buf, 1, sz, out) == sz);
    fclose(out);
    free(buf);
    return ok;
}

static bool wildcard_match_ci(const char* pat, const char* str) {
    // Win32 FindFirstFile treats "*.*" as matching all names (including names with no dot)
    if (strcmp(pat, "*.*") == 0) return true;
    while (*pat) {
        if (*pat == '*') {
            while (*pat == '*') pat++;
            if (!*pat) return true;
            while (*str) {
                if (wildcard_match_ci(pat, str)) return true;
                str++;
            }
            return false;
        } else if (*pat == '?') {
            if (!*str) return false;
            pat++; str++;
        } else {
            if (tolower((unsigned char)*pat) != tolower((unsigned char)*str)) return false;
            pat++; str++;
        }
    }
    return *str == '\0';
}

static void find_add(WWFindHandle* fh, const char* name, bool is_dir, uint32_t size) {
    for (size_t i = 0; i < fh->count; i++) {
        if (strcasecmp(fh->names[i], name) == 0) return;
    }
    size_t n = fh->count + 1;
    fh->names = (char**)realloc(fh->names, n * sizeof(char*));
    fh->is_dirs = (bool*)realloc(fh->is_dirs, n * sizeof(bool));
    fh->sizes = (uint32_t*)realloc(fh->sizes, n * sizeof(uint32_t));
    fh->names[fh->count] = strdup(name);
    fh->is_dirs[fh->count] = is_dir;
    fh->sizes[fh->count] = size;
    fh->count = n;
}

bool ww_vfs_list_dir(WWProcess* p, const char* win_dir, const char* pattern, WWFindHandle* out) {
    char rel[512];
    bool is_save = false;
    vfs_normalize_path(p, win_dir, rel, sizeof(rel), &is_save);
    char low_dir[512];
    str_to_lower(rel, low_dir, sizeof(low_dir));
    size_t dir_len = strlen(low_dir);

    char save_path[1024];
    if (p->save_dir[0]) {
        if (rel[0]) snprintf(save_path, sizeof(save_path), "%s/%s", p->save_dir, rel);
        else snprintf(save_path, sizeof(save_path), "%s", p->save_dir);
        DIR* d = opendir(save_path);
        if (d) {
            struct dirent* de;
            while ((de = readdir(d)) != NULL) {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
                if (!wildcard_match_ci(pattern, de->d_name)) continue;
                char full[1024];
                snprintf(full, sizeof(full), "%s/%s", save_path, de->d_name);
                struct stat st;
                if (stat(full, &st) == 0) {
                    find_add(out, de->d_name, S_ISDIR(st.st_mode), (uint32_t)st.st_size);
                }
            }
            closedir(d);
        }
    }

    const WWVfsIndex* idx = (const WWVfsIndex*)p->vfs_index;
    if (idx) {
        for (size_t i = 0; i < idx->count; i++) {
            const char* k = idx->entries[i].key_lower;
            const char* sub = NULL;
            if (dir_len == 0) {
                if (strchr(k, '/') == NULL) sub = k;
            } else if (strncmp(k, low_dir, dir_len) == 0 && k[dir_len] == '/') {
                const char* rem = k + dir_len + 1;
                if (strchr(rem, '/') == NULL) sub = rem;
            }
            if (sub && wildcard_match_ci(pattern, sub)) {
                const char* base = strrchr(idx->entries[i].real_path, '/');
                const char* disp = base ? base + 1 : sub;
                find_add(out, disp, idx->entries[i].is_dir, idx->entries[i].size);
            }
        }
    }
    return out->count > 0;
}
