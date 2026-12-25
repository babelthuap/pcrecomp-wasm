/*
 * hle_vfs.c - Demand-paged HTTP-Range pack VFS + OPFS save overlay for Emscripten.
 *
 * All POSIX/stdio calls from win32hle/ C files are redirected here via hle_vfs.h.
 * Non-VFS paths, fds < 0x4000, libc FILE* (stdin/stdout/stderr), and libc DIR*
 * pass straight through to libc.
 */
#define HLE_VFS_IMPL
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/stat.h>
#include <dirent.h>
#include <limits.h>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif

#include "win32hle.h"
#include "hle_vfs.h"

#ifdef __EMSCRIPTEN__

/* ---- SAB RPC constants (must match web/io_worker.js) ---- */
#define HDR_REQ_SEQ   0
#define HDR_RESP_SEQ  1
#define HDR_OP        2
#define HDR_ARG0      3
#define HDR_ARG1      4
#define HDR_ARG2      5
#define HDR_ARG3      6
#define HDR_STATUS    7
#define HDR_RET_LEN   8
#define HDR_PATH_LEN  9

#define OP_READ_BLOCK  1
#define OP_READ_SAVE   2
#define OP_WRITE_SAVE  3
#define OP_TRUNC_SAVE  4
#define OP_UNLINK_SAVE 5
#define OP_RENAME_SAVE 6
#define OP_MKDIR_SAVE  7
#define OP_LIST_SAVES  8
#define OP_SYNC_META   9
#define OP_FLUSH_SAVE  10

#define VFS_DATA_CAP   (2u * 1024u * 1024u)
#define VFS_BLOCK_SIZE 262144u
#define VFS_FD_BASE    0x4000
#define MAX_VFDS       2048
#define MAX_VFILES     128
#define MAX_VDIRS      64
#define MAX_PACKS      8
#define BLK_CACHE_SLOTS 128
#define OV_CACHE_SLOTS 8
#define OV_CACHE_MAX_SIZE 65536u
#define VFILE_BUF_SIZE 4096u
#define VFS_PATH_MAX   1024
#define VFS_NAME_MAX   256

#define VFS_GAME_ROOT "/game"
#define VFS_SAVE_ROOT "/opfs/save"

/* ---- Shared RPC buffers in Wasm linear memory ---- */
_Alignas(64) static int32_t g_rpc_hdr[16];
_Alignas(64) static uint8_t g_rpc_data[VFS_DATA_CAP];
static pthread_mutex_t g_rpc_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_vfs_ready = 0;
static int g_rpc_attached = 0;

/* ---- Pack metadata ---- */
typedef struct {
    int id;
    uint32_t block_size;
    uint64_t size;
    char url[256];
} vfs_pack_t;
static vfs_pack_t g_packs[MAX_PACKS];
static int g_npacks = 0;

/* ---- Block LRU cache (C-side RAM cache in front of OPFS slab) ---- */
typedef struct {
    int valid;
    int pack_id;
    uint32_t block_idx;
    uint32_t last_used;
    uint8_t data[VFS_BLOCK_SIZE];
} blk_slot_t;
static blk_slot_t g_blk_cache[BLK_CACHE_SLOTS];
static uint32_t g_blk_tick = 0;
static pthread_mutex_t g_blk_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t g_blk_fetch_buf[VFS_BLOCK_SIZE];
static pthread_mutex_t g_blk_fetch_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- Small overlay file RAM cache (eliminates repeated SAB RPCs for conquests.ini, etc.) ---- */
typedef struct {
    int valid;
    char key[VFS_PATH_MAX];
    uint32_t size;
    uint32_t last_used;
    uint8_t data[OV_CACHE_MAX_SIZE];
} ov_cache_slot_t;
static ov_cache_slot_t g_ov_cache[OV_CACHE_SLOTS];
static uint32_t g_ov_tick = 0;

/* ---- VFS directory/file tree node ---- */
typedef struct vfs_node {
    char *key;               /* lowercase relative path (e.g. "conquests/lsans.ttf") */
    char *orig;              /* preserved-case relative path */
    char *name;              /* preserved-case basename */
    int pack;                /* >= 0 pack id, -1 virtual/dir/media/overlay-only */
    uint64_t off;
    uint64_t size;
    int64_t mtime;
    uint8_t is_dir;
    uint8_t in_pack;         /* originally present in manifest */
    uint8_t in_overlay;      /* present in OPFS save overlay */
    uint8_t deleted;         /* tombstoned in overlay */
    uint32_t ino;
    struct vfs_node *parent;
    struct vfs_node *first_child;
    struct vfs_node *next_sibling;
} vfs_node_t;

/* Open-addressing hash map for nodes */
static vfs_node_t **g_node_ht = NULL;
static size_t g_node_cap = 0;
static size_t g_node_count = 0;
static uint32_t g_next_ino = 1;
static vfs_node_t *g_root_node = NULL;

/* Media maps */
typedef struct {
    char *key;
    hle_vfs_video_info_t info;
} video_ent_t;
static video_ent_t *g_video_ht = NULL;
static size_t g_video_cap = 0;

typedef struct {
    char *key;
    hle_vfs_music_info_t info;
} music_ent_t;
static music_ent_t *g_music_ht = NULL;
static size_t g_music_cap = 0;

/* Virtual cwd & metadata lock */
static char g_cwd[VFS_PATH_MAX] = "/game/Conquests";
static pthread_mutex_t g_vfs_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- Open FD, FILE, DIR tables ---- */
typedef struct {
    int used;
    char key[VFS_PATH_MAX];
    char orig[VFS_PATH_MAX];
    int pack;
    uint64_t off;
    uint64_t size;
    int64_t mtime;
    uint8_t is_dir;
    uint8_t in_overlay;
    uint8_t flags_rd;
    uint8_t flags_wr;
    uint8_t flags_append;
    uint32_t ino;
    int64_t pos;
} vfs_fd_t;
static vfs_fd_t g_vfds[MAX_VFDS];

typedef struct {
    int used;
    int fd;
    int eof;
    int err;
    size_t rpos;
    size_t rlen;
    size_t wlen;
    uint8_t rbuf[VFILE_BUF_SIZE];
    uint8_t wbuf[VFILE_BUF_SIZE];
} vfs_file_t;
static vfs_file_t g_vfiles[MAX_VFILES];

typedef struct {
    int used;
    size_t count;
    size_t idx;
    char **names;
    uint8_t *is_dir;
    uint32_t *inos;
    struct dirent cur;
} vfs_dir_t;
static vfs_dir_t g_vdirs[MAX_VDIRS];

static int is_vfile(const FILE *f) {
    return f && (const vfs_file_t *)f >= &g_vfiles[0] &&
           (const vfs_file_t *)f < &g_vfiles[MAX_VFILES];
}
static int is_vdir(const DIR *d) {
    return d && (const vfs_dir_t *)d >= &g_vdirs[0] &&
           (const vfs_dir_t *)d < &g_vdirs[MAX_VDIRS];
}

/* ---- Utilities ---- */
static uint64_t fnv1a(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= *p;
        h *= 1099511628211ULL;
    }
    return h;
}

static void str_lower_copy(char *dst, const char *src, size_t n) {
    size_t i = 0;
    for (; src[i] && i + 1 < n; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
    }
    dst[i] = 0;
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static const char *base_name(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

/* ---- Node hash table ---- */
static void node_ht_grow(void) {
    size_t new_cap = g_node_cap ? g_node_cap * 2 : 16384;
    vfs_node_t **nht = (vfs_node_t **)calloc(new_cap, sizeof(*nht));
    if (!nht) return;
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < g_node_cap; i++) {
        vfs_node_t *nd = g_node_ht[i];
        if (!nd) continue;
        size_t idx = (size_t)(fnv1a(nd->key) & mask);
        while (nht[idx]) idx = (idx + 1) & mask;
        nht[idx] = nd;
    }
    free(g_node_ht);
    g_node_ht = nht;
    g_node_cap = new_cap;
}

static vfs_node_t *node_find_locked(const char *key_low) {
    if (!g_node_ht || !g_node_cap) return NULL;
    size_t mask = g_node_cap - 1;
    size_t idx = (size_t)(fnv1a(key_low) & mask);
    while (g_node_ht[idx]) {
        if (strcmp(g_node_ht[idx]->key, key_low) == 0) return g_node_ht[idx];
        idx = (idx + 1) & mask;
    }
    return NULL;
}

static vfs_node_t *node_insert_locked(const char *key_low, const char *orig) {
    vfs_node_t *nd = node_find_locked(key_low);
    if (nd) return nd;
    if ((g_node_count + 1) * 10 >= g_node_cap * 7) node_ht_grow();
    nd = (vfs_node_t *)calloc(1, sizeof(*nd));
    if (!nd) return NULL;
    nd->key = xstrdup(key_low);
    nd->orig = xstrdup(orig);
    nd->name = xstrdup(base_name(orig));
    nd->pack = -1;
    nd->ino = g_next_ino++;
    size_t mask = g_node_cap - 1;
    size_t idx = (size_t)(fnv1a(key_low) & mask);
    while (g_node_ht[idx]) idx = (idx + 1) & mask;
    g_node_ht[idx] = nd;
    g_node_count++;
    return nd;
}

static void node_attach_parent_locked(vfs_node_t *nd) {
    if (!nd || nd->parent || nd == g_root_node) return;
    if (!nd->key[0]) {
        g_root_node = nd;
        return;
    }
    const char *sl = strrchr(nd->key, '/');
    vfs_node_t *par = NULL;
    if (!sl) {
        par = g_root_node;
    } else {
        size_t pl = (size_t)(sl - nd->key);
        char pkey[VFS_PATH_MAX], porig[VFS_PATH_MAX];
        if (pl >= sizeof pkey) pl = sizeof pkey - 1;
        memcpy(pkey, nd->key, pl); pkey[pl] = 0;
        memcpy(porig, nd->orig, pl); porig[pl] = 0;
        par = node_find_locked(pkey);
        if (!par) {
            par = node_insert_locked(pkey, porig);
            if (par) {
                par->is_dir = 1;
                par->in_pack = 0;
                node_attach_parent_locked(par);
            }
        }
    }
    if (par) {
        nd->parent = par;
        nd->next_sibling = par->first_child;
        par->first_child = nd;
    }
}

static vfs_node_t *node_upsert_overlay_locked(const char *orig_rel, uint64_t size, int is_dir, int deleted) {
    char clean[VFS_PATH_MAX], low[VFS_PATH_MAX];
    size_t k = 0;
    const char *p = orig_rel;
    while (*p == '/' || *p == '\\') p++;
    while (*p && k + 1 < sizeof clean) {
        char c = *p++;
        if (c == '\\') c = '/';
        if (c == '/' && k > 0 && clean[k - 1] == '/') continue;
        clean[k++] = c;
    }
    while (k > 0 && clean[k - 1] == '/') k--;
    clean[k] = 0;
    if (!clean[0]) return g_root_node;
    str_lower_copy(low, clean, sizeof low);

    vfs_node_t *nd = node_find_locked(low);
    if (!nd) {
        if (deleted) return NULL;
        nd = node_insert_locked(low, clean);
        if (!nd) return NULL;
        nd->is_dir = (uint8_t)is_dir;
        node_attach_parent_locked(nd);
    }
    if (deleted) {
        nd->deleted = 1;
        nd->in_overlay = 0;
    } else {
        nd->deleted = 0;
        nd->in_overlay = 1;
        nd->is_dir = (uint8_t)(is_dir ? 1 : nd->is_dir);
        if (!nd->is_dir) nd->size = size;
    }
    return nd;
}

/* ---- Media hash tables ---- */
static void video_insert(const char *key_low, const hle_vfs_video_info_t *info) {
    if (!g_video_ht) {
        g_video_cap = 64;
        g_video_ht = (video_ent_t *)calloc(g_video_cap, sizeof(*g_video_ht));
        if (!g_video_ht) return;
    }
    size_t mask = g_video_cap - 1;
    size_t idx = (size_t)(fnv1a(key_low) & mask);
    while (g_video_ht[idx].key) {
        if (strcmp(g_video_ht[idx].key, key_low) == 0) {
            g_video_ht[idx].info = *info;
            return;
        }
        idx = (idx + 1) & mask;
    }
    g_video_ht[idx].key = xstrdup(key_low);
    g_video_ht[idx].info = *info;
}

static void music_insert(const char *key_low, const hle_vfs_music_info_t *info) {
    if (!g_music_ht) {
        g_music_cap = 256;
        g_music_ht = (music_ent_t *)calloc(g_music_cap, sizeof(*g_music_ht));
        if (!g_music_ht) return;
    }
    size_t mask = g_music_cap - 1;
    size_t idx = (size_t)(fnv1a(key_low) & mask);
    while (g_music_ht[idx].key) {
        if (strcmp(g_music_ht[idx].key, key_low) == 0) {
            g_music_ht[idx].info = *info;
            return;
        }
        idx = (idx + 1) & mask;
    }
    g_music_ht[idx].key = xstrdup(key_low);
    g_music_ht[idx].info = *info;
}

/* ---- Tiny zero-dependency JSON parser for our manifest & saves list ---- */
typedef struct {
    const char *p;
    const char *end;
} js_t;

static void js_ws(js_t *j) {
    while (j->p < j->end) {
        char c = *j->p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') j->p++;
        else break;
    }
}

static int js_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int js_str(js_t *j, char *out, size_t cap) {
    js_ws(j);
    if (j->p >= j->end || *j->p != '"') return 0;
    j->p++;
    size_t k = 0;
    while (j->p < j->end && *j->p != '"') {
        unsigned char c = (unsigned char)*j->p++;
        if (c == '\\' && j->p < j->end) {
            char e = *j->p++;
            switch (e) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                int cp = 0;
                for (int i = 0; i < 4 && j->p < j->end; i++) {
                    int d = js_hex(*j->p++);
                    if (d < 0) d = 0;
                    cp = (cp << 4) | d;
                }
                c = (cp < 128) ? (unsigned char)cp : '?';
                break;
            }
            default: c = (unsigned char)e; break;
            }
        }
        if (out && k + 1 < cap) out[k++] = (char)c;
    }
    if (j->p < j->end && *j->p == '"') j->p++;
    if (out && cap) out[k] = 0;
    return 1;
}

static int js_i64(js_t *j, int64_t *out) {
    js_ws(j);
    int neg = 0;
    if (j->p < j->end && *j->p == '-') { neg = 1; j->p++; }
    if (j->p >= j->end || *j->p < '0' || *j->p > '9') return 0;
    int64_t v = 0;
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
        v = v * 10 + (*j->p++ - '0');
    }
    /* skip optional fraction/exp */
    if (j->p < j->end && *j->p == '.') {
        j->p++;
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') j->p++;
    }
    if (j->p < j->end && (*j->p == 'e' || *j->p == 'E')) {
        j->p++;
        if (j->p < j->end && (*j->p == '+' || *j->p == '-')) j->p++;
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') j->p++;
    }
    if (out) *out = neg ? -v : v;
    return 1;
}

static void js_skip(js_t *j) {
    js_ws(j);
    if (j->p >= j->end) return;
    char c = *j->p;
    if (c == '"') { js_str(j, NULL, 0); return; }
    if (c == '{') {
        j->p++;
        js_ws(j);
        if (j->p < j->end && *j->p == '}') { j->p++; return; }
        while (j->p < j->end) {
            js_str(j, NULL, 0);
            js_ws(j); if (j->p < j->end && *j->p == ':') j->p++;
            js_skip(j);
            js_ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == '}') { j->p++; break; }
            break;
        }
        return;
    }
    if (c == '[') {
        j->p++;
        js_ws(j);
        if (j->p < j->end && *j->p == ']') { j->p++; return; }
        while (j->p < j->end) {
            js_skip(j);
            js_ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == ']') { j->p++; break; }
            break;
        }
        return;
    }
    while (j->p < j->end) {
        char ch = *j->p;
        if (ch == ',' || ch == '}' || ch == ']' || ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') break;
        j->p++;
    }
}

static void parse_packs_array(js_t *j) {
    js_ws(j);
    if (j->p >= j->end || *j->p != '[') { js_skip(j); return; }
    j->p++;
    while (j->p < j->end) {
        js_ws(j);
        if (*j->p == ']') { j->p++; break; }
        if (*j->p != '{') { js_skip(j); continue; }
        j->p++;
        vfs_pack_t pk;
        memset(&pk, 0, sizeof pk);
        pk.id = -1;
        pk.block_size = VFS_BLOCK_SIZE;
        while (j->p < j->end) {
            js_ws(j);
            if (*j->p == '}') { j->p++; break; }
            char fk[64];
            if (!js_str(j, fk, sizeof fk)) break;
            js_ws(j); if (j->p < j->end && *j->p == ':') j->p++;
            int64_t iv = 0;
            if (!strcmp(fk, "id") && js_i64(j, &iv)) pk.id = (int)iv;
            else if (!strcmp(fk, "block_size") && js_i64(j, &iv)) pk.block_size = (uint32_t)iv;
            else if (!strcmp(fk, "size") && js_i64(j, &iv)) pk.size = (uint64_t)iv;
            else if (!strcmp(fk, "url")) js_str(j, pk.url, sizeof pk.url);
            else js_skip(j);
            js_ws(j); if (j->p < j->end && *j->p == ',') j->p++;
        }
        if (pk.id >= 0 && g_npacks < MAX_PACKS) g_packs[g_npacks++] = pk;
        js_ws(j); if (j->p < j->end && *j->p == ',') j->p++;
    }
}

static void parse_files_object(js_t *j) {
    js_ws(j);
    if (j->p >= j->end || *j->p != '{') { js_skip(j); return; }
    j->p++;
    char key[VFS_PATH_MAX], orig[VFS_PATH_MAX], fk[32];
    while (j->p < j->end) {
        js_ws(j);
        if (*j->p == '}') { j->p++; break; }
        if (!js_str(j, key, sizeof key)) break;
        js_ws(j); if (j->p < j->end && *j->p == ':') j->p++;
        js_ws(j);
        if (j->p >= j->end || *j->p != '{') { js_skip(j); }
        else {
            j->p++;
            int pack = -1, is_dir = 0;
            int64_t off = 0, size = 0, mtime = 0;
            orig[0] = 0;
            while (j->p < j->end) {
                js_ws(j);
                if (*j->p == '}') { j->p++; break; }
                if (!js_str(j, fk, sizeof fk)) break;
                js_ws(j); if (j->p < j->end && *j->p == ':') j->p++;
                int64_t iv = 0;
                if (!strcmp(fk, "orig")) js_str(j, orig, sizeof orig);
                else if (!strcmp(fk, "pack") && js_i64(j, &iv)) pack = (int)iv;
                else if (!strcmp(fk, "off") && js_i64(j, &iv)) off = iv;
                else if (!strcmp(fk, "size") && js_i64(j, &iv)) size = iv;
                else if (!strcmp(fk, "mtime") && js_i64(j, &iv)) mtime = iv;
                else if (!strcmp(fk, "is_dir") && js_i64(j, &iv)) is_dir = (int)iv;
                else js_skip(j);
                js_ws(j); if (j->p < j->end && *j->p == ',') j->p++;
            }
            if (!orig[0]) snprintf(orig, sizeof orig, "%s", key);
            vfs_node_t *nd = node_insert_locked(key, orig);
            if (nd) {
                nd->pack = pack;
                nd->off = (uint64_t)off;
                nd->size = (uint64_t)size;
                nd->mtime = mtime;
                nd->is_dir = (uint8_t)(is_dir ? 1 : 0);
                nd->in_pack = 1;
            }
        }
        js_ws(j); if (j->p < j->end && *j->p == ',') j->p++;
    }
    /* Attach parent pointers in a second pass once all nodes exist */
    for (size_t i = 0; i < g_node_cap; i++) {
        if (g_node_ht[i]) node_attach_parent_locked(g_node_ht[i]);
    }
}

static void parse_music_object(js_t *j) {
    js_ws(j);
    if (j->p >= j->end || *j->p != '{') { js_skip(j); return; }
    j->p++;
    char key[VFS_PATH_MAX], fk[32];
    while (j->p < j->end) {
        js_ws(j);
        if (*j->p == '}') { j->p++; break; }
        if (!js_str(j, key, sizeof key)) break;
        js_ws(j); if (j->p < j->end && *j->p == ':') j->p++;
        js_ws(j);
        if (j->p >= j->end || *j->p != '{') { js_skip(j); }
        else {
            j->p++;
            hle_vfs_music_info_t info;
            memset(&info, 0, sizeof info);
            while (j->p < j->end) {
                js_ws(j);
                if (*j->p == '}') { j->p++; break; }
                if (!js_str(j, fk, sizeof fk)) break;
                js_ws(j); if (j->p < j->end && *j->p == ':') j->p++;
                int64_t iv = 0;
                if (!strcmp(fk, "id") && js_i64(j, &iv)) info.id = (uint32_t)iv;
                else if (!strcmp(fk, "url")) js_str(j, info.url, sizeof info.url);
                else if (!strcmp(fk, "real_size") && js_i64(j, &iv)) info.real_size = (uint32_t)iv;
                else if (!strcmp(fk, "duration_ms") && js_i64(j, &iv)) info.duration_ms = (uint32_t)iv;
                else if (!strcmp(fk, "rate") && js_i64(j, &iv)) info.rate = (uint32_t)iv;
                else if (!strcmp(fk, "ch") && js_i64(j, &iv)) info.ch = (uint32_t)iv;
                else if (!strcmp(fk, "bitrate") && js_i64(j, &iv)) info.bitrate = (uint32_t)iv;
                else js_skip(j);
                js_ws(j); if (j->p < j->end && *j->p == ',') j->p++;
            }
            music_insert(key, &info);
        }
        js_ws(j); if (j->p < j->end && *j->p == ',') j->p++;
    }
}

static void parse_video_object(js_t *j) {
    js_ws(j);
    if (j->p >= j->end || *j->p != '{') { js_skip(j); return; }
    j->p++;
    char key[VFS_PATH_MAX], fk[32];
    while (j->p < j->end) {
        js_ws(j);
        if (*j->p == '}') { j->p++; break; }
        if (!js_str(j, key, sizeof key)) break;
        js_ws(j); if (j->p < j->end && *j->p == ':') j->p++;
        js_ws(j);
        if (j->p >= j->end || *j->p != '{') { js_skip(j); }
        else {
            j->p++;
            hle_vfs_video_info_t info;
            memset(&info, 0, sizeof info);
            while (j->p < j->end) {
                js_ws(j);
                if (*j->p == '}') { j->p++; break; }
                if (!js_str(j, fk, sizeof fk)) break;
                js_ws(j); if (j->p < j->end && *j->p == ':') j->p++;
                int64_t iv = 0;
                if (!strcmp(fk, "url")) js_str(j, info.url, sizeof info.url);
                else if (!strcmp(fk, "w") && js_i64(j, &iv)) info.w = (uint32_t)iv;
                else if (!strcmp(fk, "h") && js_i64(j, &iv)) info.h = (uint32_t)iv;
                else if (!strcmp(fk, "fps_num") && js_i64(j, &iv)) info.fps_num = (uint32_t)iv;
                else if (!strcmp(fk, "fps_den") && js_i64(j, &iv)) info.fps_den = (uint32_t)iv;
                else if (!strcmp(fk, "frames") && js_i64(j, &iv)) info.frames = (uint32_t)iv;
                else js_skip(j);
                js_ws(j); if (j->p < j->end && *j->p == ',') j->p++;
            }
            video_insert(key, &info);
        }
        js_ws(j); if (j->p < j->end && *j->p == ',') j->p++;
    }
}

static void parse_initial_saves(const char *json, size_t len) {
    if (!json || !len) return;
    js_t j = { json, json + len };
    js_ws(&j);
    if (j.p >= j.end || *j.p != '[') return;
    j.p++;
    char path[VFS_PATH_MAX], fk[32];
    while (j.p < j.end) {
        js_ws(&j);
        if (*j.p == ']') { j.p++; break; }
        if (*j.p != '{') { js_skip(&j); continue; }
        j.p++;
        path[0] = 0;
        int64_t size = 0, is_dir = 0;
        while (j.p < j.end) {
            js_ws(&j);
            if (*j.p == '}') { j.p++; break; }
            if (!js_str(&j, fk, sizeof fk)) break;
            js_ws(&j); if (j.p < j.end && *j.p == ':') j.p++;
            int64_t iv = 0;
            if (!strcmp(fk, "path")) js_str(&j, path, sizeof path);
            else if (!strcmp(fk, "size") && js_i64(&j, &iv)) size = iv;
            else if (!strcmp(fk, "is_dir") && js_i64(&j, &iv)) is_dir = iv;
            else js_skip(&j);
            js_ws(&j); if (j.p < j.end && *j.p == ',') j.p++;
        }
        if (path[0]) node_upsert_overlay_locked(path, (uint64_t)size, (int)is_dir, 0);
        js_ws(&j); if (j.p < j.end && *j.p == ',') j.p++;
    }
}

/* ---- Overlay RAM cache helpers (caller holds g_vfs_lock) ---- */
static ov_cache_slot_t *ov_cache_find_locked(const char *key_low) {
    for (int i = 0; i < OV_CACHE_SLOTS; i++) {
        if (g_ov_cache[i].valid && strcmp(g_ov_cache[i].key, key_low) == 0) {
            g_ov_cache[i].last_used = ++g_ov_tick;
            return &g_ov_cache[i];
        }
    }
    return NULL;
}

static void ov_cache_invalidate_locked(const char *key_low) {
    for (int i = 0; i < OV_CACHE_SLOTS; i++) {
        if (g_ov_cache[i].valid && strcmp(g_ov_cache[i].key, key_low) == 0) {
            g_ov_cache[i].valid = 0;
        }
    }
}

static void ov_cache_put_locked(const char *key_low, const uint8_t *data, uint32_t size) {
    if (size > OV_CACHE_MAX_SIZE) {
        ov_cache_invalidate_locked(key_low);
        return;
    }
    int slot = -1;
    uint32_t oldest_tick = UINT32_MAX;
    for (int i = 0; i < OV_CACHE_SLOTS; i++) {
        if (g_ov_cache[i].valid && strcmp(g_ov_cache[i].key, key_low) == 0) {
            slot = i;
            break;
        }
        if (!g_ov_cache[i].valid) {
            slot = i;
            oldest_tick = 0;
        } else if (g_ov_cache[i].last_used < oldest_tick) {
            oldest_tick = g_ov_cache[i].last_used;
            slot = i;
        }
    }
    if (slot < 0) return;
    ov_cache_slot_t *oc = &g_ov_cache[slot];
    oc->valid = 1;
    snprintf(oc->key, sizeof oc->key, "%s", key_low);
    oc->size = size;
    oc->last_used = ++g_ov_tick;
    if (size && data) memcpy(oc->data, data, size);
}

/* ---- SAB RPC bridge ---- */
static void ensure_rpc_attached(void) {
    if (__atomic_load_n(&g_rpc_attached, __ATOMIC_ACQUIRE)) return;
    int need = EM_ASM_INT({
        return (globalThis._hleVfsSab !== HEAPU8.buffer || globalThis._hleVfsLen !== HEAPU8.byteLength) ? 1 : 0;
    });
    if (need) {
        MAIN_THREAD_EM_ASM({
            if (Module['civ3AttachVfsRpc']) {
                globalThis._hleVfsSab = HEAPU8.buffer;
                globalThis._hleVfsLen = HEAPU8.byteLength;
                Module['civ3AttachVfsRpc']($0, $1, $2);
            }
        }, g_rpc_hdr, g_rpc_data, (int)VFS_DATA_CAP);
    }
    __atomic_store_n(&g_rpc_attached, 1, __ATOMIC_RELEASE);
}

static int vfs_rpc_locked_data(int op, int32_t arg0, uint64_t off, uint32_t len,
                               const void *in_path, uint32_t path_len,
                               const void *in_payload, uint32_t payload_len,
                               void *out_buf, uint32_t out_cap, uint32_t *out_len) {
    ensure_rpc_attached();
    if (path_len + payload_len > VFS_DATA_CAP) return -EINVAL;
    if (in_path && path_len) memcpy(g_rpc_data, in_path, path_len);
    if (in_payload && payload_len) memcpy(g_rpc_data + path_len, in_payload, payload_len);

    int status = EM_ASM_INT({
        const hdr = new Int32Array(HEAPU8.buffer, $0, 16);
        Atomics.store(hdr, 2, $1);
        Atomics.store(hdr, 3, $2);
        Atomics.store(hdr, 4, $3);
        Atomics.store(hdr, 5, $4);
        Atomics.store(hdr, 6, $5);
        Atomics.store(hdr, 9, $6);
        const newReq = (Atomics.load(hdr, 0) + 1) | 0;
        Atomics.store(hdr, 0, newReq);
        Atomics.notify(hdr, 0, 1);
        for (;;) {
            const resp = Atomics.load(hdr, 1);
            if (resp === newReq) break;
            Atomics.wait(hdr, 1, resp);
        }
        return Atomics.load(hdr, 7);
    }, g_rpc_hdr, op, arg0, (int32_t)(off & 0xFFFFFFFFu), (int32_t)(off >> 32),
       (int32_t)len, (int32_t)path_len);

    uint32_t ret_len = (uint32_t)__atomic_load_n(&g_rpc_hdr[HDR_RET_LEN], __ATOMIC_ACQUIRE);
    if (status == 0 && out_buf && out_cap && ret_len) {
        uint32_t copy = ret_len < out_cap ? ret_len : out_cap;
        memcpy(out_buf, g_rpc_data, copy);
    }
    if (out_len) *out_len = ret_len;
    return status;
}

static int vfs_rpc(int op, int32_t arg0, uint64_t off, uint32_t len,
                   const void *in_path, uint32_t path_len,
                   const void *in_payload, uint32_t payload_len,
                   void *out_buf, uint32_t out_cap, uint32_t *out_len) {
    if (!g_vfs_ready) return -EIO;
    hle_block_begin();
    pthread_mutex_lock(&g_rpc_lock);
    int r = vfs_rpc_locked_data(op, arg0, off, len, in_path, path_len, in_payload, payload_len,
                                out_buf, out_cap, out_len);
    pthread_mutex_unlock(&g_rpc_lock);
    hle_block_end();
    return r;
}

/* ---- Read a single pack block into the C LRU cache ---- */
static const uint8_t *get_pack_block(int pack_id, uint32_t block_idx, int *out_err) {
    pthread_mutex_lock(&g_blk_lock);
    int oldest = 0;
    uint32_t oldest_tick = UINT32_MAX;
    for (int i = 0; i < BLK_CACHE_SLOTS; i++) {
        if (g_blk_cache[i].valid && g_blk_cache[i].pack_id == pack_id && g_blk_cache[i].block_idx == block_idx) {
            g_blk_cache[i].last_used = ++g_blk_tick;
            pthread_mutex_unlock(&g_blk_lock);
            return g_blk_cache[i].data;
        }
        if (!g_blk_cache[i].valid) { oldest = i; oldest_tick = 0; }
        else if (g_blk_cache[i].last_used < oldest_tick) {
            oldest_tick = g_blk_cache[i].last_used;
            oldest = i;
        }
    }
    pthread_mutex_unlock(&g_blk_lock);

    /* Fetch outside g_blk_lock using a static scratch buffer serialized by g_blk_fetch_lock
     * (no per-miss 256 KiB malloc/free). */
    pthread_mutex_lock(&g_blk_fetch_lock);
    uint32_t got = 0;
    int st = vfs_rpc(OP_READ_BLOCK, pack_id, block_idx, VFS_BLOCK_SIZE, NULL, 0, NULL, 0,
                     g_blk_fetch_buf, VFS_BLOCK_SIZE, &got);
    if (st < 0) {
        pthread_mutex_unlock(&g_blk_fetch_lock);
        if (out_err) *out_err = -st;
        return NULL;
    }

    pthread_mutex_lock(&g_blk_lock);
    /* Re-check in case another thread filled this block while we waited,
     * and recompute the LRU victim slot under g_blk_lock. */
    oldest = 0;
    oldest_tick = UINT32_MAX;
    for (int i = 0; i < BLK_CACHE_SLOTS; i++) {
        if (g_blk_cache[i].valid && g_blk_cache[i].pack_id == pack_id && g_blk_cache[i].block_idx == block_idx) {
            g_blk_cache[i].last_used = ++g_blk_tick;
            const uint8_t *ptr = g_blk_cache[i].data;
            pthread_mutex_unlock(&g_blk_lock);
            pthread_mutex_unlock(&g_blk_fetch_lock);
            return ptr;
        }
        if (!g_blk_cache[i].valid) { oldest = i; oldest_tick = 0; }
        else if (g_blk_cache[i].last_used < oldest_tick) {
            oldest_tick = g_blk_cache[i].last_used;
            oldest = i;
        }
    }
    blk_slot_t *sl = &g_blk_cache[oldest];
    sl->valid = 1;
    sl->pack_id = pack_id;
    sl->block_idx = block_idx;
    sl->last_used = ++g_blk_tick;
    if (got < VFS_BLOCK_SIZE) memset(sl->data + got, 0, VFS_BLOCK_SIZE - got);
    memcpy(sl->data, g_blk_fetch_buf, got < VFS_BLOCK_SIZE ? got : VFS_BLOCK_SIZE);
    const uint8_t *ptr = sl->data;
    pthread_mutex_unlock(&g_blk_lock);
    pthread_mutex_unlock(&g_blk_fetch_lock);
    return ptr;
}

static ssize_t read_from_pack(int pack_id, uint64_t file_off, uint64_t file_size,
                              uint64_t pos, void *buf, size_t n) {
    if (pos >= file_size) return 0;
    uint64_t avail = file_size - pos;
    if (n > avail) n = (size_t)avail;
    size_t done = 0;
    uint8_t *out = (uint8_t *)buf;
    while (done < n) {
        uint64_t abs_off = file_off + pos + done;
        uint32_t blk_idx = (uint32_t)(abs_off / VFS_BLOCK_SIZE);
        uint32_t blk_off = (uint32_t)(abs_off % VFS_BLOCK_SIZE);
        size_t chunk = VFS_BLOCK_SIZE - blk_off;
        if (chunk > n - done) chunk = n - done;
        int err = 0;
        const uint8_t *blk = get_pack_block(pack_id, blk_idx, &err);
        if (!blk) {
            if (done > 0) break;
            errno = err ? err : EIO;
            return -1;
        }
        memcpy(out + done, blk + blk_off, chunk);
        done += chunk;
    }
    return (ssize_t)done;
}

/* ---- Path classification & normalization ---- */
static int has_prefix(const char *p, const char *pfx) {
    size_t l = strlen(pfx);
    return strncmp(p, pfx, l) == 0 && (p[l] == '/' || p[l] == 0);
}

static int lex_normalize_abs(const char *in, char *out, size_t cap) {
    if (!cap) return 0;
    out[0] = '/'; out[1] = 0;
    size_t olen = 1;
    const char *p = in;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        const char *e = p;
        while (*e && *e != '/' && *e != '\\') e++;
        size_t cl = (size_t)(e - p);
        if (cl == 1 && p[0] == '.') {
            /* skip */
        } else if (cl == 2 && p[0] == '.' && p[1] == '.') {
            if (olen > 1) {
                while (olen > 1 && out[olen - 1] != '/') olen--;
                if (olen > 1) olen--;
                out[olen] = 0;
            }
        } else {
            size_t need = (olen > 1 ? 1 : 0) + cl;
            if (olen + need + 1 >= cap) return 0;
            if (olen > 1) out[olen++] = '/';
            memcpy(out + olen, p, cl);
            olen += cl;
            out[olen] = 0;
        }
        p = e;
    }
    return 1;
}

/* Returns 1 if path maps into VFS (sets rel_out to relative path without leading slash,
 * and *is_save_root_out to 1 if /opfs/save). Returns 0 if non-VFS host path. */
static int vfs_resolve_path(const char *path, char *rel_out, size_t cap, int *is_save_root_out) {
    if (!path || !*path) return 0;
    char joined[VFS_PATH_MAX], norm[VFS_PATH_MAX];
    if (path[0] == '/' || path[0] == '\\') {
        snprintf(joined, sizeof joined, "%s", path);
    } else if (g_vfs_ready) {
        pthread_mutex_lock(&g_vfs_lock);
        snprintf(joined, sizeof joined, "%s/%s", g_cwd, path);
        pthread_mutex_unlock(&g_vfs_lock);
    } else {
        return 0;
    }
    if (!lex_normalize_abs(joined, norm, sizeof norm)) return 0;
    if (has_prefix(norm, VFS_GAME_ROOT)) {
        const char *r = norm + strlen(VFS_GAME_ROOT);
        while (*r == '/') r++;
        if (rel_out && cap) snprintf(rel_out, cap, "%s", r);
        if (is_save_root_out) *is_save_root_out = 0;
        return 1;
    }
    if (has_prefix(norm, VFS_SAVE_ROOT)) {
        const char *r = norm + strlen(VFS_SAVE_ROOT);
        while (*r == '/') r++;
        if (rel_out && cap) snprintf(rel_out, cap, "%s", r);
        if (is_save_root_out) *is_save_root_out = 1;
        return 1;
    }
    return 0;
}

int hle_vfs_is_vfs_path(const char *path) {
    if (!g_vfs_ready || !path || !*path) return 0;
    return vfs_resolve_path(path, NULL, 0, NULL);
}

/* O(1) case-insensitive resolution directly against g_node_ht.
 * Returns: 1 if found (writes canonical /game/... or /opfs/save/...),
 *          0 if not found (still writes normalized path for writers),
 *         -1 if not a VFS path. */
int hle_vfs_resolve_host_path(const char *path, char *out, size_t cap) {
    if (!g_vfs_ready || !path || !*path || !out || !cap) return -1;
    char rel[VFS_PATH_MAX], low[VFS_PATH_MAX];
    int is_save = 0;
    if (!vfs_resolve_path(path, rel, sizeof rel, &is_save)) return -1;
    str_lower_copy(low, rel, sizeof low);

    pthread_mutex_lock(&g_vfs_lock);
    if (is_save && !low[0]) {
        snprintf(out, cap, "%s", VFS_SAVE_ROOT);
        pthread_mutex_unlock(&g_vfs_lock);
        return 1;
    }
    vfs_node_t *nd = node_find_locked(low);
    if (nd && !nd->deleted) {
        snprintf(out, cap, "%s%s%s", is_save ? VFS_SAVE_ROOT : VFS_GAME_ROOT,
                 nd->orig[0] ? "/" : "", nd->orig);
        pthread_mutex_unlock(&g_vfs_lock);
        return 1;
    }
    snprintf(out, cap, "%s%s%s", is_save ? VFS_SAVE_ROOT : VFS_GAME_ROOT,
             rel[0] ? "/" : "", rel);
    pthread_mutex_unlock(&g_vfs_lock);
    return 0;
}

/* ---- Media path normalization & lookup ---- */
static void normalize_media_key(const char *in, char *out, size_t cap) {
    char tmp[VFS_PATH_MAX];
    size_t k = 0;
    const char *p = in ? in : "";
    /* Strip drive letter (e.g. C:\) */
    if (((p[0] | 0x20) >= 'a' && (p[0] | 0x20) <= 'z') && p[1] == ':') p += 2;
    while (*p && k + 1 < sizeof tmp) {
        char c = *p++;
        tmp[k++] = (c == '\\') ? '/' : c;
    }
    tmp[k] = 0;
    if (tmp[0] != '/' && g_vfs_ready) {
        char joined[VFS_PATH_MAX], norm[VFS_PATH_MAX];
        pthread_mutex_lock(&g_vfs_lock);
        snprintf(joined, sizeof joined, "%s/%s", g_cwd, tmp);
        pthread_mutex_unlock(&g_vfs_lock);
        if (lex_normalize_abs(joined, norm, sizeof norm)) {
            if (has_prefix(norm, VFS_GAME_ROOT)) {
                const char *r = norm + strlen(VFS_GAME_ROOT);
                while (*r == '/') r++;
                str_lower_copy(out, r, cap);
                return;
            }
        }
    }
    char norm[VFS_PATH_MAX];
    if (tmp[0] == '/' && lex_normalize_abs(tmp, norm, sizeof norm)) {
        const char *r = norm;
        if (has_prefix(r, VFS_GAME_ROOT)) r += strlen(VFS_GAME_ROOT);
        else if (has_prefix(r, VFS_SAVE_ROOT)) r += strlen(VFS_SAVE_ROOT);
        while (*r == '/') r++;
        str_lower_copy(out, r, cap);
        return;
    }
    const char *r = tmp;
    while (*r == '/') r++;
    str_lower_copy(out, r, cap);
}

int hle_vfs_lookup_video(const char *guest_or_host_path, hle_vfs_video_info_t *out) {
    if (!g_vfs_ready || !g_video_ht || !guest_or_host_path || !*guest_or_host_path) return 0;
    char key[VFS_PATH_MAX];
    normalize_media_key(guest_or_host_path, key, sizeof key);
    /* Try direct key, then strip leading components if absolute guest path had install prefix */
    for (const char *try_k = key; try_k && *try_k; ) {
        size_t mask = g_video_cap - 1;
        size_t idx = (size_t)(fnv1a(try_k) & mask);
        while (g_video_ht[idx].key) {
            if (strcmp(g_video_ht[idx].key, try_k) == 0) {
                if (out) *out = g_video_ht[idx].info;
                return 1;
            }
            idx = (idx + 1) & mask;
        }
        const char *sl = strchr(try_k, '/');
        try_k = sl ? sl + 1 : NULL;
    }
    return 0;
}

int hle_vfs_lookup_music(const char *guest_or_host_path, hle_vfs_music_info_t *out) {
    if (!g_vfs_ready || !g_music_ht || !guest_or_host_path || !*guest_or_host_path) return 0;
    char key[VFS_PATH_MAX];
    normalize_media_key(guest_or_host_path, key, sizeof key);
    for (const char *try_k = key; try_k && *try_k; ) {
        size_t mask = g_music_cap - 1;
        size_t idx = (size_t)(fnv1a(try_k) & mask);
        while (g_music_ht[idx].key) {
            if (strcmp(g_music_ht[idx].key, try_k) == 0) {
                if (out) *out = g_music_ht[idx].info;
                return 1;
            }
            idx = (idx + 1) & mask;
        }
        const char *sl = strchr(try_k, '/');
        try_k = sl ? sl + 1 : NULL;
    }
    return 0;
}

/* ---- Public init / notify ---- */
int hle_vfs_init(const char *manifest_json, size_t manifest_len,
                 const char *initial_saves_json, size_t saves_len) {
    if (!manifest_json || !manifest_len) return -1;

    pthread_mutex_lock(&g_vfs_lock);
    g_npacks = 0;
    g_root_node = node_insert_locked("", "");
    if (g_root_node) { g_root_node->is_dir = 1; g_root_node->in_pack = 1; }

    js_t j = { manifest_json, manifest_json + manifest_len };
    js_ws(&j);
    if (j.p >= j.end || *j.p != '{') {
        pthread_mutex_unlock(&g_vfs_lock);
        return -1;
    }
    j.p++;
    char fk[64];
    while (j.p < j.end) {
        js_ws(&j);
        if (*j.p == '}') { j.p++; break; }
        if (!js_str(&j, fk, sizeof fk)) break;
        js_ws(&j); if (j.p < j.end && *j.p == ':') j.p++;
        if (!strcmp(fk, "packs")) parse_packs_array(&j);
        else if (!strcmp(fk, "files")) parse_files_object(&j);
        else if (!strcmp(fk, "music")) parse_music_object(&j);
        else if (!strcmp(fk, "video")) parse_video_object(&j);
        else js_skip(&j);
        js_ws(&j); if (j.p < j.end && *j.p == ',') j.p++;
    }

    parse_initial_saves(initial_saves_json, saves_len);
    g_vfs_ready = 1;
    pthread_mutex_unlock(&g_vfs_lock);

    MAIN_THREAD_EM_ASM({
        if (Module['civ3AttachVfsRpc']) {
            globalThis._hleVfsSab = HEAPU8.buffer;
            globalThis._hleVfsLen = HEAPU8.byteLength;
            Module['civ3AttachVfsRpc']($0, $1, $2);
        }
    }, g_rpc_hdr, g_rpc_data, (int)VFS_DATA_CAP);
    __atomic_store_n(&g_rpc_attached, 1, __ATOMIC_RELEASE);

    fprintf(stderr, "[vfs] init ok: %d packs, %zu nodes\n", g_npacks, g_node_count);
    return 0;
}

void hle_vfs_overlay_notify(const char *rel_path, uint32_t size, int deleted) {
    if (!g_vfs_ready || !rel_path) return;
    char low[VFS_PATH_MAX];
    str_lower_copy(low, rel_path, sizeof low);
    pthread_mutex_lock(&g_vfs_lock);
    ov_cache_invalidate_locked(low);
    node_upsert_overlay_locked(rel_path, size, 0, deleted);
    pthread_mutex_unlock(&g_vfs_lock);
}

/* ---- Promote a pack file into OPFS overlay (copy-on-write) ---- */
static int promote_to_overlay(const char *orig_rel, int pack_id, uint64_t pack_off, uint64_t file_size) {
    uint32_t plen = (uint32_t)strlen(orig_rel) + 1;
    uint32_t max_chunk = VFS_DATA_CAP - plen;
    uint8_t *buf = (uint8_t *)malloc(max_chunk);
    if (!buf) return -ENOMEM;

    uint64_t pos = 0;
    int st = vfs_rpc(OP_TRUNC_SAVE, 0, 0, 0, orig_rel, plen, NULL, 0, NULL, 0, NULL);
    if (st < 0) { free(buf); return st; }

    while (pos < file_size) {
        size_t want = (size_t)((file_size - pos) < max_chunk ? (file_size - pos) : max_chunk);
        ssize_t r = read_from_pack(pack_id, pack_off, file_size, pos, buf, want);
        if (r < 0) { free(buf); return -errno; }
        if (r == 0) break;
        st = vfs_rpc(OP_WRITE_SAVE, 0, pos, (uint32_t)r, orig_rel, plen, buf, (uint32_t)r, NULL, 0, NULL);
        if (st < 0) { free(buf); return st; }
        pos += (uint64_t)r;
    }
    free(buf);
    return 0;
}

/* ---- FD helpers ---- */
static int is_vfd(int fd) { return fd >= VFS_FD_BASE && fd < VFS_FD_BASE + MAX_VFDS; }

static void fill_stat_from_fields(struct stat *st, uint64_t size, int64_t mtime, int is_dir, int writable, uint32_t ino) {
    memset(st, 0, sizeof *st);
    st->st_dev = 1;
    st->st_ino = ino ? ino : 1;
    st->st_nlink = is_dir ? 2 : 1;
    st->st_mode = (is_dir ? S_IFDIR : S_IFREG) | (writable ? 0755 : 0555);
    if (!is_dir) st->st_mode = S_IFREG | (writable ? 0644 : 0444);
    st->st_size = (off_t)size;
    st->st_blksize = 4096;
    st->st_blocks = (blkcnt_t)((size + 511) / 512);
    st->st_mtime = (time_t)mtime;
    st->st_atime = (time_t)mtime;
    st->st_ctime = (time_t)mtime;
}

/* ---- POSIX API ---- */
int hle_vfs_open(const char *path, int flags, ...) {
    if (!hle_vfs_is_vfs_path(path)) {
        if (flags & O_CREAT) {
            va_list ap;
            va_start(ap, flags);
            mode_t mode = (mode_t)va_arg(ap, int);
            va_end(ap);
            return open(path, flags, mode);
        }
        return open(path, flags);
    }

    char rel[VFS_PATH_MAX], low[VFS_PATH_MAX];
    int is_save = 0;
    vfs_resolve_path(path, rel, sizeof rel, &is_save);
    str_lower_copy(low, rel, sizeof low);

    int acc = flags & O_ACCMODE;
    int rd = (acc == O_RDONLY || acc == O_RDWR);
    int wr = (acc == O_WRONLY || acc == O_RDWR);
    int creat = (flags & O_CREAT) != 0;
    int excl = (flags & O_EXCL) != 0;
    int trunc = (flags & O_TRUNC) != 0;
    int append = (flags & O_APPEND) != 0;

    pthread_mutex_lock(&g_vfs_lock);
    vfs_node_t *nd = node_find_locked(low);
    int exists = nd && !nd->deleted;
    if (exists && nd->is_dir && wr) {
        pthread_mutex_unlock(&g_vfs_lock);
        errno = EISDIR;
        return -1;
    }
    if (exists && creat && excl) {
        pthread_mutex_unlock(&g_vfs_lock);
        errno = EEXIST;
        return -1;
    }
    if (!exists && !creat) {
        pthread_mutex_unlock(&g_vfs_lock);
        errno = ENOENT;
        return -1;
    }

    int need_promote = 0;
    int p_pack = -1;
    uint64_t p_off = 0, p_size = 0;
    char orig[VFS_PATH_MAX];
    int64_t mtime = 0;
    int is_dir = 0;
    int in_overlay = 0;
    uint32_t ino = 0;

    if (exists) {
        snprintf(orig, sizeof orig, "%s", nd->orig);
        p_pack = nd->pack;
        p_off = nd->off;
        p_size = nd->size;
        mtime = nd->mtime;
        is_dir = nd->is_dir;
        in_overlay = nd->in_overlay;
        ino = nd->ino;
        if (wr && !in_overlay && !is_dir) {
            if (!trunc && p_pack >= 0 && p_size > 0) need_promote = 1;
        }
    } else {
        snprintf(orig, sizeof orig, "%s", rel);
        in_overlay = 1;
    }
    pthread_mutex_unlock(&g_vfs_lock);

    uint32_t plen = (uint32_t)strlen(orig) + 1;
    if (need_promote) {
        int st = promote_to_overlay(orig, p_pack, p_off, p_size);
        if (st < 0) { errno = -st; return -1; }
        in_overlay = 1;
        p_pack = -1;
    } else if (wr && (trunc || !exists || !in_overlay)) {
        int st = vfs_rpc(OP_TRUNC_SAVE, 0, 0, 0, orig, plen, NULL, 0, NULL, 0, NULL);
        if (st < 0) {
            fprintf(stderr, "[vfs] OP_TRUNC_SAVE failed for '%s': %d\n", orig, st);
            errno = -st;
            return -1;
        }
        in_overlay = 1;
        p_pack = -1;
        if (trunc || !exists) p_size = 0;
    }

    pthread_mutex_lock(&g_vfs_lock);
    if (wr && in_overlay) {
        if (trunc || !exists) ov_cache_invalidate_locked(low);
        nd = node_upsert_overlay_locked(orig, p_size, 0, 0);
        if (nd) ino = nd->ino;
    }
    int slot = -1;
    for (int i = 0; i < MAX_VFDS; i++) {
        if (!g_vfds[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_vfs_lock);
        errno = EMFILE;
        return -1;
    }
    vfs_fd_t *f = &g_vfds[slot];
    memset(f, 0, sizeof *f);
    f->used = 1;
    snprintf(f->key, sizeof f->key, "%s", low);
    snprintf(f->orig, sizeof f->orig, "%s", orig);
    f->pack = p_pack;
    f->off = p_off;
    f->size = p_size;
    f->mtime = mtime;
    f->is_dir = (uint8_t)is_dir;
    f->in_overlay = (uint8_t)in_overlay;
    f->flags_rd = (uint8_t)rd;
    f->flags_wr = (uint8_t)wr;
    f->flags_append = (uint8_t)append;
    f->ino = ino;
    f->pos = append ? (int64_t)p_size : 0;
    pthread_mutex_unlock(&g_vfs_lock);
    return VFS_FD_BASE + slot;
}

int hle_vfs_close(int fd) {
    if (!is_vfd(fd)) return close(fd);
    pthread_mutex_lock(&g_vfs_lock);
    int slot = fd - VFS_FD_BASE;
    if (!g_vfds[slot].used) {
        pthread_mutex_unlock(&g_vfs_lock);
        errno = EBADF;
        return -1;
    }
    int need_flush = g_vfds[slot].in_overlay && g_vfds[slot].flags_wr;
    char orig[VFS_PATH_MAX];
    if (need_flush) snprintf(orig, sizeof orig, "%s", g_vfds[slot].orig);
    g_vfds[slot].used = 0;
    pthread_mutex_unlock(&g_vfs_lock);
    if (need_flush) {
        vfs_rpc(OP_FLUSH_SAVE, 0, 0, 0, orig, (uint32_t)strlen(orig) + 1, NULL, 0, NULL, 0, NULL);
    }
    return 0;
}

int hle_vfs_dup(int fd) {
    if (!is_vfd(fd)) return dup(fd);
    pthread_mutex_lock(&g_vfs_lock);
    int slot = fd - VFS_FD_BASE;
    if (!g_vfds[slot].used) {
        pthread_mutex_unlock(&g_vfs_lock);
        errno = EBADF;
        return -1;
    }
    int nslot = -1;
    for (int i = 0; i < MAX_VFDS; i++) {
        if (!g_vfds[i].used) { nslot = i; break; }
    }
    if (nslot < 0) {
        pthread_mutex_unlock(&g_vfs_lock);
        errno = EMFILE;
        return -1;
    }
    g_vfds[nslot] = g_vfds[slot];
    g_vfds[nslot].used = 1;
    pthread_mutex_unlock(&g_vfs_lock);
    return VFS_FD_BASE + nslot;
}

static uint64_t fd_live_size_locked(vfs_fd_t *f) {
    if (f->in_overlay) {
        vfs_node_t *nd = node_find_locked(f->key);
        if (nd && !nd->deleted) {
            f->size = nd->size;
            return nd->size;
        }
    }
    return f->size;
}

ssize_t hle_vfs_pread(int fd, void *buf, size_t n, off_t off) {
    if (!is_vfd(fd)) return pread(fd, buf, n, off);
    if (off < 0) { errno = EINVAL; return -1; }
    if (n == 0) return 0;

    pthread_mutex_lock(&g_vfs_lock);
    int slot = fd - VFS_FD_BASE;
    if (!g_vfds[slot].used) { pthread_mutex_unlock(&g_vfs_lock); errno = EBADF; return -1; }
    fd_live_size_locked(&g_vfds[slot]);
    vfs_fd_t snap = g_vfds[slot];
    pthread_mutex_unlock(&g_vfs_lock);

    if (snap.is_dir) { errno = EISDIR; return -1; }
    if (!snap.in_overlay) {
        if (snap.pack < 0) return 0; /* external media stub */
        return read_from_pack(snap.pack, snap.off, snap.size, (uint64_t)off, buf, n);
    }

    /* Fast path: serve small overlay files (e.g. conquests.ini) straight from RAM cache */
    if (snap.size <= OV_CACHE_MAX_SIZE) {
        pthread_mutex_lock(&g_vfs_lock);
        ov_cache_slot_t *oc = ov_cache_find_locked(snap.key);
        if (oc) {
            if ((uint64_t)off >= oc->size) {
                pthread_mutex_unlock(&g_vfs_lock);
                return 0;
            }
            size_t avail = (size_t)(oc->size - (uint64_t)off);
            size_t take = n < avail ? n : avail;
            memcpy(buf, oc->data + (size_t)off, take);
            pthread_mutex_unlock(&g_vfs_lock);
            return (ssize_t)take;
        }
        pthread_mutex_unlock(&g_vfs_lock);

        uint32_t plen = (uint32_t)strlen(snap.orig) + 1;
        uint32_t fetch_len = (uint32_t)OV_CACHE_MAX_SIZE;
        uint8_t *whole = (uint8_t *)malloc(fetch_len);
        if (whole) {
            uint32_t got = 0;
            int st = vfs_rpc(OP_READ_SAVE, 0, 0, fetch_len, snap.orig, plen,
                             NULL, 0, whole, fetch_len, &got);
            if (st == 0) {
                pthread_mutex_lock(&g_vfs_lock);
                if (got < OV_CACHE_MAX_SIZE) ov_cache_put_locked(snap.key, whole, got);
                if ((uint64_t)off >= got) {
                    pthread_mutex_unlock(&g_vfs_lock);
                    free(whole);
                    return 0;
                }
                size_t avail = (size_t)(got - (uint64_t)off);
                size_t take = n < avail ? n : avail;
                memcpy(buf, whole + (size_t)off, take);
                pthread_mutex_unlock(&g_vfs_lock);
                free(whole);
                return (ssize_t)take;
            }
            free(whole);
        }
    }

    uint32_t plen = (uint32_t)strlen(snap.orig) + 1;
    size_t done = 0;
    uint8_t *out = (uint8_t *)buf;
    while (done < n) {
        uint32_t chunk = (uint32_t)((n - done) > VFS_DATA_CAP ? VFS_DATA_CAP : (n - done));
        uint32_t got = 0;
        int st = vfs_rpc(OP_READ_SAVE, 0, (uint64_t)off + done, chunk, snap.orig, plen,
                         NULL, 0, out + done, chunk, &got);
        if (st < 0) {
            if (done > 0) break;
            errno = -st;
            return -1;
        }
        if (got == 0) break;
        done += got;
        if (got < chunk) break;
    }
    return (ssize_t)done;
}

ssize_t hle_vfs_read(int fd, void *buf, size_t n) {
    if (!is_vfd(fd)) return read(fd, buf, n);
    pthread_mutex_lock(&g_vfs_lock);
    int slot = fd - VFS_FD_BASE;
    if (!g_vfds[slot].used) { pthread_mutex_unlock(&g_vfs_lock); errno = EBADF; return -1; }
    off_t pos = (off_t)g_vfds[slot].pos;
    pthread_mutex_unlock(&g_vfs_lock);

    ssize_t r = hle_vfs_pread(fd, buf, n, pos);
    if (r > 0) {
        pthread_mutex_lock(&g_vfs_lock);
        if (g_vfds[slot].used) g_vfds[slot].pos += r;
        pthread_mutex_unlock(&g_vfs_lock);
    }
    return r;
}

ssize_t hle_vfs_write(int fd, const void *buf, size_t n) {
    if (!is_vfd(fd)) return write(fd, buf, n);
    if (n == 0) return 0;

    pthread_mutex_lock(&g_vfs_lock);
    int slot = fd - VFS_FD_BASE;
    if (!g_vfds[slot].used || !g_vfds[slot].flags_wr) {
        pthread_mutex_unlock(&g_vfs_lock);
        errno = EBADF;
        return -1;
    }
    fd_live_size_locked(&g_vfds[slot]);
    vfs_fd_t snap = g_vfds[slot];
    if (snap.flags_append) snap.pos = (int64_t)snap.size;
    pthread_mutex_unlock(&g_vfs_lock);

    uint32_t plen = (uint32_t)strlen(snap.orig) + 1;
    uint32_t max_chunk = VFS_DATA_CAP - plen;
    size_t done = 0;
    const uint8_t *inp = (const uint8_t *)buf;
    while (done < n) {
        uint32_t chunk = (uint32_t)((n - done) > max_chunk ? max_chunk : (n - done));
        uint32_t got = 0;
        int st = vfs_rpc(OP_WRITE_SAVE, 0, (uint64_t)snap.pos + done, chunk, snap.orig, plen,
                         inp + done, chunk, NULL, 0, &got);
        if (st < 0) {
            if (done > 0) break;
            errno = -st;
            return -1;
        }
        done += got ? got : chunk;
    }

    pthread_mutex_lock(&g_vfs_lock);
    uint64_t new_pos = (uint64_t)snap.pos + done;
    if (g_vfds[slot].used) {
        g_vfds[slot].pos = (int64_t)new_pos;
        if (new_pos > g_vfds[slot].size) g_vfds[slot].size = new_pos;
        vfs_node_t *nd = node_find_locked(g_vfds[slot].key);
        if (nd && new_pos > nd->size) nd->size = new_pos;
        ov_cache_invalidate_locked(g_vfds[slot].key);
    }
    pthread_mutex_unlock(&g_vfs_lock);
    return (ssize_t)done;
}

off_t hle_vfs_lseek(int fd, off_t off, int whence) {
    if (!is_vfd(fd)) return lseek(fd, off, whence);
    pthread_mutex_lock(&g_vfs_lock);
    int slot = fd - VFS_FD_BASE;
    if (!g_vfds[slot].used) { pthread_mutex_unlock(&g_vfs_lock); errno = EBADF; return -1; }
    int64_t base = 0;
    if (whence == SEEK_CUR) base = g_vfds[slot].pos;
    else if (whence == SEEK_END) base = (int64_t)fd_live_size_locked(&g_vfds[slot]);
    else if (whence != SEEK_SET) { pthread_mutex_unlock(&g_vfs_lock); errno = EINVAL; return -1; }
    int64_t next = base + (int64_t)off;
    if (next < 0) { pthread_mutex_unlock(&g_vfs_lock); errno = EINVAL; return -1; }
    g_vfds[slot].pos = next;
    pthread_mutex_unlock(&g_vfs_lock);
    return (off_t)next;
}

int hle_vfs_fstat(int fd, struct stat *st) {
    if (!is_vfd(fd)) return fstat(fd, st);
    pthread_mutex_lock(&g_vfs_lock);
    int slot = fd - VFS_FD_BASE;
    if (!g_vfds[slot].used) { pthread_mutex_unlock(&g_vfs_lock); errno = EBADF; return -1; }
    fd_live_size_locked(&g_vfds[slot]);
    vfs_fd_t snap = g_vfds[slot];
    pthread_mutex_unlock(&g_vfs_lock);
    fill_stat_from_fields(st, snap.size, snap.mtime, snap.is_dir, snap.in_overlay, snap.ino);
    return 0;
}

int hle_vfs_stat(const char *path, struct stat *st) {
    if (!hle_vfs_is_vfs_path(path)) return stat(path, st);
    char rel[VFS_PATH_MAX], low[VFS_PATH_MAX];
    int is_save = 0;
    vfs_resolve_path(path, rel, sizeof rel, &is_save);
    str_lower_copy(low, rel, sizeof low);

    pthread_mutex_lock(&g_vfs_lock);
    if (is_save && !low[0]) {
        pthread_mutex_unlock(&g_vfs_lock);
        fill_stat_from_fields(st, 0, 0, 1, 1, 1);
        return 0;
    }
    vfs_node_t *nd = node_find_locked(low);
    if (!nd || nd->deleted) {
        pthread_mutex_unlock(&g_vfs_lock);
        errno = ENOENT;
        return -1;
    }
    fill_stat_from_fields(st, nd->size, nd->mtime, nd->is_dir, 1, nd->ino);
    pthread_mutex_unlock(&g_vfs_lock);
    return 0;
}

int hle_vfs_access(const char *path, int mode) {
    (void)mode;
    if (!hle_vfs_is_vfs_path(path)) return access(path, mode);
    struct stat st;
    return hle_vfs_stat(path, &st);
}

int hle_vfs_ftruncate(int fd, off_t len) {
    if (!is_vfd(fd)) return ftruncate(fd, len);
    if (len < 0) { errno = EINVAL; return -1; }
    pthread_mutex_lock(&g_vfs_lock);
    int slot = fd - VFS_FD_BASE;
    if (!g_vfds[slot].used || !g_vfds[slot].flags_wr) {
        pthread_mutex_unlock(&g_vfs_lock);
        errno = EBADF;
        return -1;
    }
    char orig[VFS_PATH_MAX], key[VFS_PATH_MAX];
    snprintf(orig, sizeof orig, "%s", g_vfds[slot].orig);
    snprintf(key, sizeof key, "%s", g_vfds[slot].key);
    pthread_mutex_unlock(&g_vfs_lock);

    uint32_t plen = (uint32_t)strlen(orig) + 1;
    int st = vfs_rpc(OP_TRUNC_SAVE, 0, (uint64_t)len, 0, orig, plen, NULL, 0, NULL, 0, NULL);
    if (st < 0) { errno = -st; return -1; }

    pthread_mutex_lock(&g_vfs_lock);
    if (g_vfds[slot].used) g_vfds[slot].size = (uint64_t)len;
    vfs_node_t *nd = node_find_locked(key);
    if (nd) nd->size = (uint64_t)len;
    ov_cache_invalidate_locked(key);
    pthread_mutex_unlock(&g_vfs_lock);
    return 0;
}

int hle_vfs_mkdir(const char *path, mode_t mode) {
    (void)mode;
    if (!hle_vfs_is_vfs_path(path)) return mkdir(path, mode);
    char rel[VFS_PATH_MAX], low[VFS_PATH_MAX];
    vfs_resolve_path(path, rel, sizeof rel, NULL);
    if (!rel[0]) { errno = EEXIST; return -1; }
    str_lower_copy(low, rel, sizeof low);

    pthread_mutex_lock(&g_vfs_lock);
    vfs_node_t *nd = node_find_locked(low);
    if (nd && !nd->deleted) { pthread_mutex_unlock(&g_vfs_lock); errno = EEXIST; return -1; }
    pthread_mutex_unlock(&g_vfs_lock);

    uint32_t plen = (uint32_t)strlen(rel) + 1;
    int st = vfs_rpc(OP_MKDIR_SAVE, 0, 0, 0, rel, plen, NULL, 0, NULL, 0, NULL);
    if (st < 0) { errno = -st; return -1; }

    pthread_mutex_lock(&g_vfs_lock);
    node_upsert_overlay_locked(rel, 0, 1, 0);
    pthread_mutex_unlock(&g_vfs_lock);
    return 0;
}

int hle_vfs_rmdir(const char *path) {
    if (!hle_vfs_is_vfs_path(path)) return rmdir(path);
    char rel[VFS_PATH_MAX], low[VFS_PATH_MAX];
    vfs_resolve_path(path, rel, sizeof rel, NULL);
    str_lower_copy(low, rel, sizeof low);

    pthread_mutex_lock(&g_vfs_lock);
    vfs_node_t *nd = node_find_locked(low);
    if (!nd || nd->deleted) { pthread_mutex_unlock(&g_vfs_lock); errno = ENOENT; return -1; }
    if (!nd->is_dir) { pthread_mutex_unlock(&g_vfs_lock); errno = ENOTDIR; return -1; }
    int in_ov = nd->in_overlay;
    char orig[VFS_PATH_MAX];
    snprintf(orig, sizeof orig, "%s", nd->orig);
    pthread_mutex_unlock(&g_vfs_lock);

    if (in_ov) {
        vfs_rpc(OP_UNLINK_SAVE, 0, 0, 0, orig, (uint32_t)strlen(orig) + 1, NULL, 0, NULL, 0, NULL);
    }
    pthread_mutex_lock(&g_vfs_lock);
    nd = node_find_locked(low);
    if (nd) { nd->deleted = 1; nd->in_overlay = 0; }
    ov_cache_invalidate_locked(low);
    pthread_mutex_unlock(&g_vfs_lock);
    return 0;
}

int hle_vfs_unlink(const char *path) {
    if (!hle_vfs_is_vfs_path(path)) return unlink(path);
    char rel[VFS_PATH_MAX], low[VFS_PATH_MAX];
    vfs_resolve_path(path, rel, sizeof rel, NULL);
    str_lower_copy(low, rel, sizeof low);

    pthread_mutex_lock(&g_vfs_lock);
    vfs_node_t *nd = node_find_locked(low);
    if (!nd || nd->deleted) { pthread_mutex_unlock(&g_vfs_lock); errno = ENOENT; return -1; }
    if (nd->is_dir) { pthread_mutex_unlock(&g_vfs_lock); errno = EISDIR; return -1; }
    int in_ov = nd->in_overlay;
    char orig[VFS_PATH_MAX];
    snprintf(orig, sizeof orig, "%s", nd->orig);
    pthread_mutex_unlock(&g_vfs_lock);

    if (in_ov) {
        vfs_rpc(OP_UNLINK_SAVE, 0, 0, 0, orig, (uint32_t)strlen(orig) + 1, NULL, 0, NULL, 0, NULL);
    }
    pthread_mutex_lock(&g_vfs_lock);
    nd = node_find_locked(low);
    if (nd) { nd->deleted = 1; nd->in_overlay = 0; }
    ov_cache_invalidate_locked(low);
    pthread_mutex_unlock(&g_vfs_lock);
    return 0;
}

int hle_vfs_rename(const char *oldp, const char *newp) {
    int ov = hle_vfs_is_vfs_path(oldp);
    int nv = hle_vfs_is_vfs_path(newp);
    if (!ov && !nv) return rename(oldp, newp);
    if (ov != nv) { errno = EXDEV; return -1; }

    char orel[VFS_PATH_MAX], nrel[VFS_PATH_MAX], olow[VFS_PATH_MAX], nlow[VFS_PATH_MAX];
    vfs_resolve_path(oldp, orel, sizeof orel, NULL);
    vfs_resolve_path(newp, nrel, sizeof nrel, NULL);
    str_lower_copy(olow, orel, sizeof olow);
    str_lower_copy(nlow, nrel, sizeof nlow);

    pthread_mutex_lock(&g_vfs_lock);
    vfs_node_t *nd = node_find_locked(olow);
    if (!nd || nd->deleted) { pthread_mutex_unlock(&g_vfs_lock); errno = ENOENT; return -1; }
    char oorig[VFS_PATH_MAX];
    snprintf(oorig, sizeof oorig, "%s", nd->orig);
    int in_ov = nd->in_overlay;
    int p_pack = nd->pack;
    uint64_t p_off = nd->off, p_size = nd->size;
    pthread_mutex_unlock(&g_vfs_lock);

    if (!in_ov) {
        if (p_pack >= 0) {
            int st = promote_to_overlay(nrel, p_pack, p_off, p_size);
            if (st < 0) { errno = -st; return -1; }
        } else { errno = EROFS; return -1; }
    } else {
        char pair[VFS_PATH_MAX * 2 + 2];
        uint32_t l1 = (uint32_t)strlen(oorig);
        uint32_t l2 = (uint32_t)strlen(nrel);
        if (l1 + 1 + l2 >= sizeof pair) { errno = ENAMETOOLONG; return -1; }
        memcpy(pair, oorig, l1);
        pair[l1] = '\0';
        memcpy(pair + l1 + 1, nrel, l2);
        pair[l1 + 1 + l2] = '\0';
        int st = vfs_rpc(OP_RENAME_SAVE, 0, 0, 0, pair, l1 + 1 + l2, NULL, 0, NULL, 0, NULL);
        if (st < 0) { errno = -st; return -1; }
    }

    pthread_mutex_lock(&g_vfs_lock);
    nd = node_find_locked(olow);
    if (nd) { nd->deleted = 1; nd->in_overlay = 0; }
    ov_cache_invalidate_locked(olow);
    ov_cache_invalidate_locked(nlow);
    node_upsert_overlay_locked(nrel, p_size, 0, 0);
    pthread_mutex_unlock(&g_vfs_lock);
    return 0;
}

char *hle_vfs_realpath(const char *path, char *resolved) {
    if (!hle_vfs_is_vfs_path(path)) return realpath(path, resolved);
    char rel[VFS_PATH_MAX], low[VFS_PATH_MAX], full[VFS_PATH_MAX];
    int is_save = 0;
    vfs_resolve_path(path, rel, sizeof rel, &is_save);
    str_lower_copy(low, rel, sizeof low);

    pthread_mutex_lock(&g_vfs_lock);
    if (is_save && !low[0]) {
        snprintf(full, sizeof full, "%s", VFS_SAVE_ROOT);
    } else {
        vfs_node_t *nd = node_find_locked(low);
        if (!nd || nd->deleted) {
            pthread_mutex_unlock(&g_vfs_lock);
            errno = ENOENT;
            return NULL;
        }
        snprintf(full, sizeof full, "%s%s%s", is_save ? VFS_SAVE_ROOT : VFS_GAME_ROOT,
                 nd->orig[0] ? "/" : "", nd->orig);
    }
    pthread_mutex_unlock(&g_vfs_lock);

    if (resolved) {
        snprintf(resolved, PATH_MAX, "%s", full);
        return resolved;
    }
    return xstrdup(full);
}

int hle_vfs_chdir(const char *path) {
    if (!hle_vfs_is_vfs_path(path)) return chdir(path);
    char rel[VFS_PATH_MAX], low[VFS_PATH_MAX];
    int is_save = 0;
    vfs_resolve_path(path, rel, sizeof rel, &is_save);
    str_lower_copy(low, rel, sizeof low);

    pthread_mutex_lock(&g_vfs_lock);
    vfs_node_t *nd = node_find_locked(low);
    if (!nd || nd->deleted || !nd->is_dir) {
        pthread_mutex_unlock(&g_vfs_lock);
        errno = nd && !nd->is_dir ? ENOTDIR : ENOENT;
        return -1;
    }
    snprintf(g_cwd, sizeof g_cwd, "%s%s%s", is_save ? VFS_SAVE_ROOT : VFS_GAME_ROOT,
             nd->orig[0] ? "/" : "", nd->orig);
    pthread_mutex_unlock(&g_vfs_lock);
    return 0;
}

char *hle_vfs_getcwd(char *buf, size_t sz) {
    if (!g_vfs_ready) return getcwd(buf, sz);
    pthread_mutex_lock(&g_vfs_lock);
    size_t len = strlen(g_cwd);
    if (buf) {
        if (len + 1 > sz) {
            pthread_mutex_unlock(&g_vfs_lock);
            errno = ERANGE;
            return NULL;
        }
        memcpy(buf, g_cwd, len + 1);
        pthread_mutex_unlock(&g_vfs_lock);
        return buf;
    }
    char *r = xstrdup(g_cwd);
    pthread_mutex_unlock(&g_vfs_lock);
    return r;
}

/* ---- Directory iteration ---- */
DIR *hle_vfs_opendir(const char *path) {
    if (!hle_vfs_is_vfs_path(path)) return opendir(path);
    char rel[VFS_PATH_MAX], low[VFS_PATH_MAX];
    vfs_resolve_path(path, rel, sizeof rel, NULL);
    str_lower_copy(low, rel, sizeof low);

    pthread_mutex_lock(&g_vfs_lock);
    vfs_node_t *dir = node_find_locked(low);
    if (!dir || dir->deleted) { pthread_mutex_unlock(&g_vfs_lock); errno = ENOENT; return NULL; }
    if (!dir->is_dir) { pthread_mutex_unlock(&g_vfs_lock); errno = ENOTDIR; return NULL; }

    int slot = -1;
    for (int i = 0; i < MAX_VDIRS; i++) {
        if (!g_vdirs[i].used) { slot = i; break; }
    }
    if (slot < 0) { pthread_mutex_unlock(&g_vfs_lock); errno = EMFILE; return NULL; }

    size_t cnt = 2;
    for (vfs_node_t *c = dir->first_child; c; c = c->next_sibling) {
        if (!c->deleted) cnt++;
    }
    vfs_dir_t *vd = &g_vdirs[slot];
    memset(vd, 0, sizeof *vd);
    vd->used = 1;
    vd->names = (char **)calloc(cnt, sizeof(char *));
    vd->is_dir = (uint8_t *)calloc(cnt, 1);
    vd->inos = (uint32_t *)calloc(cnt, sizeof(uint32_t));
    size_t k = 0;
    vd->names[k] = xstrdup(".");  vd->is_dir[k] = 1; vd->inos[k] = dir->ino; k++;
    vd->names[k] = xstrdup(".."); vd->is_dir[k] = 1; vd->inos[k] = dir->parent ? dir->parent->ino : dir->ino; k++;
    for (vfs_node_t *c = dir->first_child; c; c = c->next_sibling) {
        if (c->deleted) continue;
        vd->names[k] = xstrdup(c->name);
        vd->is_dir[k] = c->is_dir;
        vd->inos[k] = c->ino;
        k++;
    }
    vd->count = k;
    vd->idx = 0;
    pthread_mutex_unlock(&g_vfs_lock);
    return (DIR *)vd;
}

struct dirent *hle_vfs_readdir(DIR *d) {
    if (!is_vdir(d)) return readdir(d);
    vfs_dir_t *vd = (vfs_dir_t *)d;
    if (vd->idx >= vd->count) return NULL;
    size_t i = vd->idx++;
    memset(&vd->cur, 0, sizeof vd->cur);
    vd->cur.d_ino = vd->inos[i];
    vd->cur.d_type = vd->is_dir[i] ? DT_DIR : DT_REG;
    snprintf(vd->cur.d_name, sizeof vd->cur.d_name, "%s", vd->names[i]);
    return &vd->cur;
}

int hle_vfs_closedir(DIR *d) {
    if (!is_vdir(d)) return closedir(d);
    vfs_dir_t *vd = (vfs_dir_t *)d;
    for (size_t i = 0; i < vd->count; i++) free(vd->names[i]);
    free(vd->names);
    free(vd->is_dir);
    free(vd->inos);
    memset(vd, 0, sizeof *vd);
    return 0;
}

/* ---- stdio FILE* wrappers (4 KiB read/write buffered) ---- */
static int vf_flush_write(vfs_file_t *vf) {
    if (!vf || vf->wlen == 0) return 0;
    size_t off = 0;
    while (off < vf->wlen) {
        ssize_t w = hle_vfs_write(vf->fd, vf->wbuf + off, vf->wlen - off);
        if (w <= 0) {
            vf->err = 1;
            if (off > 0) {
                memmove(vf->wbuf, vf->wbuf + off, vf->wlen - off);
                vf->wlen -= off;
            }
            return -1;
        }
        off += (size_t)w;
    }
    vf->wlen = 0;
    return 0;
}

static void vf_discard_read(vfs_file_t *vf) {
    if (vf->rpos < vf->rlen) {
        off_t back = (off_t)(vf->rlen - vf->rpos);
        hle_vfs_lseek(vf->fd, -back, SEEK_CUR);
    }
    vf->rpos = 0;
    vf->rlen = 0;
}

FILE *hle_vfs_fopen(const char *path, const char *mode) {
    if (!hle_vfs_is_vfs_path(path)) return fopen(path, mode);
    if (!mode || !*mode) { errno = EINVAL; return NULL; }
    int plus = strchr(mode, '+') != NULL;
    int fl = 0;
    if (mode[0] == 'r') fl = plus ? O_RDWR : O_RDONLY;
    else if (mode[0] == 'w') fl = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
    else if (mode[0] == 'a') fl = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
    else { errno = EINVAL; return NULL; }

    int fd = hle_vfs_open(path, fl, 0644);
    if (fd < 0) return NULL;

    pthread_mutex_lock(&g_vfs_lock);
    int slot = -1;
    for (int i = 0; i < MAX_VFILES; i++) {
        if (!g_vfiles[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_vfs_lock);
        hle_vfs_close(fd);
        errno = EMFILE;
        return NULL;
    }
    g_vfiles[slot].used = 1;
    g_vfiles[slot].fd = fd;
    g_vfiles[slot].eof = 0;
    g_vfiles[slot].err = 0;
    g_vfiles[slot].rpos = 0;
    g_vfiles[slot].rlen = 0;
    g_vfiles[slot].wlen = 0;
    pthread_mutex_unlock(&g_vfs_lock);
    return (FILE *)&g_vfiles[slot];
}

int hle_vfs_fclose(FILE *f) {
    if (!is_vfile(f)) return fclose(f);
    vfs_file_t *vf = (vfs_file_t *)f;
    vf_flush_write(vf);
    int fd = vf->fd;
    pthread_mutex_lock(&g_vfs_lock);
    vf->used = 0;
    vf->fd = -1;
    vf->rpos = vf->rlen = vf->wlen = 0;
    pthread_mutex_unlock(&g_vfs_lock);
    return hle_vfs_close(fd);
}

size_t hle_vfs_fread(void *ptr, size_t sz, size_t nm, FILE *f) {
    if (!is_vfile(f)) return fread(ptr, sz, nm, f);
    if (!sz || !nm) return 0;
    vfs_file_t *vf = (vfs_file_t *)f;
    if (vf->wlen > 0 && vf_flush_write(vf) < 0) return 0;

    size_t want = sz * nm;
    size_t done = 0;
    uint8_t *out = (uint8_t *)ptr;

    while (done < want) {
        if (vf->rpos < vf->rlen) {
            size_t avail = vf->rlen - vf->rpos;
            size_t take = (want - done) < avail ? (want - done) : avail;
            memcpy(out + done, vf->rbuf + vf->rpos, take);
            vf->rpos += take;
            done += take;
            continue;
        }
        size_t rem = want - done;
        if (rem >= VFILE_BUF_SIZE) {
            ssize_t r = hle_vfs_read(vf->fd, out + done, rem);
            if (r < 0) { vf->err = 1; break; }
            if (r == 0) { vf->eof = 1; break; }
            done += (size_t)r;
        } else {
            ssize_t r = hle_vfs_read(vf->fd, vf->rbuf, VFILE_BUF_SIZE);
            if (r < 0) { vf->err = 1; break; }
            if (r == 0) { vf->eof = 1; break; }
            vf->rpos = 0;
            vf->rlen = (size_t)r;
        }
    }
    return done / sz;
}

size_t hle_vfs_fwrite(const void *ptr, size_t sz, size_t nm, FILE *f) {
    if (!is_vfile(f)) return fwrite(ptr, sz, nm, f);
    if (!sz || !nm) return 0;
    vfs_file_t *vf = (vfs_file_t *)f;
    if (vf->rpos < vf->rlen) vf_discard_read(vf);

    size_t want = sz * nm;
    const uint8_t *inp = (const uint8_t *)ptr;
    size_t done = 0;

    if (want >= VFILE_BUF_SIZE) {
        if (vf_flush_write(vf) < 0) return 0;
        while (done < want) {
            ssize_t w = hle_vfs_write(vf->fd, inp + done, want - done);
            if (w <= 0) { vf->err = 1; break; }
            done += (size_t)w;
        }
        return done / sz;
    }

    while (done < want) {
        size_t space = VFILE_BUF_SIZE - vf->wlen;
        size_t take = (want - done) < space ? (want - done) : space;
        memcpy(vf->wbuf + vf->wlen, inp + done, take);
        vf->wlen += take;
        done += take;
        if (vf->wlen == VFILE_BUF_SIZE) {
            if (vf_flush_write(vf) < 0) return 0;
        }
    }
    return done / sz;
}

int hle_vfs_fseek(FILE *f, long off, int whence) {
    if (!is_vfile(f)) return fseek(f, off, whence);
    vfs_file_t *vf = (vfs_file_t *)f;
    if (vf_flush_write(vf) < 0) return -1;
    vf_discard_read(vf);
    if (hle_vfs_lseek(vf->fd, (off_t)off, whence) < 0) return -1;
    vf->eof = 0;
    return 0;
}

long hle_vfs_ftell(FILE *f) {
    if (!is_vfile(f)) return ftell(f);
    vfs_file_t *vf = (vfs_file_t *)f;
    off_t p = hle_vfs_lseek(vf->fd, 0, SEEK_CUR);
    if (p < 0) return -1;
    return (long)p - (long)(vf->rlen - vf->rpos) + (long)vf->wlen;
}

void hle_vfs_rewind(FILE *f) {
    if (!is_vfile(f)) { rewind(f); return; }
    vfs_file_t *vf = (vfs_file_t *)f;
    vf_flush_write(vf);
    vf->rpos = vf->rlen = 0;
    hle_vfs_lseek(vf->fd, 0, SEEK_SET);
    vf->eof = 0;
    vf->err = 0;
}

int hle_vfs_fflush(FILE *f) {
    if (!f || !is_vfile(f)) return fflush(f);
    vfs_file_t *vf = (vfs_file_t *)f;
    return vf_flush_write(vf) < 0 ? EOF : 0;
}

char *hle_vfs_fgets(char *s, int n, FILE *f) {
    if (!is_vfile(f)) return fgets(s, n, f);
    if (!s || n <= 0) return NULL;
    vfs_file_t *vf = (vfs_file_t *)f;
    if (vf->wlen > 0 && vf_flush_write(vf) < 0) return NULL;

    int i = 0;
    while (i + 1 < n) {
        if (vf->rpos >= vf->rlen) {
            ssize_t r = hle_vfs_read(vf->fd, vf->rbuf, VFILE_BUF_SIZE);
            if (r < 0) { vf->err = 1; break; }
            if (r == 0) { vf->eof = 1; break; }
            vf->rpos = 0;
            vf->rlen = (size_t)r;
        }
        char c = (char)vf->rbuf[vf->rpos++];
        s[i++] = c;
        if (c == '\n') break;
    }
    if (i == 0) return NULL;
    s[i] = 0;
    return s;
}

int hle_vfs_fputs(const char *s, FILE *f) {
    if (!is_vfile(f)) return fputs(s, f);
    size_t len = strlen(s);
    if (hle_vfs_fwrite(s, 1, len, f) != len) return EOF;
    return 0;
}

#endif /* __EMSCRIPTEN__ */
