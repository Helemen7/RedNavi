// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include "rn_air.h"
#include "rn_air_abi.h"
#include "rn_vk.h"
#include <mach-o/loader.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <dirent.h>
#include <stdatomic.h>

typedef void (*free_fn)(void *, size_t);

static void *g_lib;
typedef int (*translate_stage_fn)(unsigned, const void *, size_t, const char *, rn_air_kernel_info *, uint32_t **, size_t *, char *, size_t);
static translate_stage_fn g_translate;
typedef int (*translate_fc_fn)(unsigned, const void *, size_t, const char *, const rn_air_const *, unsigned, rn_air_kernel_info *, uint32_t **, size_t *, char *, size_t);
static translate_fc_fn g_translate_fc;
typedef int (*translate_tg_fn)(unsigned, const void *, size_t, const char *, const rn_air_const *, unsigned, const rn_air_tg_length *, unsigned, rn_air_kernel_info *, uint32_t **, size_t *, char *, size_t);
static translate_tg_fn g_translate_tg;
static free_fn g_free;
typedef int (*stitch_fn)(const char *, const rn_air_stitch_fn *, unsigned, const rn_air_stitch_node *, unsigned, char **, size_t *, char *, size_t);
static stitch_fn g_stitch;
typedef int (*stitch_function_fn)(const char *, const rn_air_dag_fn *, unsigned, const rn_air_stitch_node *, unsigned, int, char **, size_t *, char *, size_t);
static stitch_function_fn g_stitch_function;
typedef int (*link_visible_fn)(const void *, size_t, const rn_air_stitch_fn *, unsigned, char **, size_t *, char *, size_t);
static link_visible_fn g_link_visible, g_link_runtime;
typedef int (*arg_layout_fn)(const void *, size_t, const char *, uint32_t, void *, char *, size_t);
static arg_layout_fn g_arg_layout;

static int g_raster_samples;
#ifdef RN_AIR_STITCHING_UUID
static enum rn_air_abi_layout g_abi_layout = RN_AIR_ABI_LEGACY_60;
#else
static enum rn_air_abi_layout g_abi_layout = RN_AIR_ABI_NATIVE;
#endif
static uint64_t lib_stamp;
static uint64_t lib_identity(const char *path);

static int load_locked(const char *dir, char *err, size_t errlen) {
    if (g_translate) return 0;
    if (!dir) dir = rn_vk_dir();
    char path[1024];
    snprintf(path, sizeof(path), "%s/librn_air2spirv.dylib", dir);
    // No DYLD_LIBRARY_PATH here: children and relaunched copies of the app inherit it, and DIR's libiconv.2.dylib then takes the place of the system's, so they die at launch with
    // "Symbol not found: _iconv" (DaVinci Resolve, 2026-11-27). The libraries in DIR find each other by @loader_path, and the translator loads LLVM in this process.
    g_lib = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    if (!g_lib) { snprintf(err, errlen, "no AIR translator: %s", dlerror()); return 1; }
    void *translate_sym = dlsym(g_lib, "rn_air_translate_stage");
    void *abi_ver_sym = dlsym(g_lib, "rn_air_abi_version");
#ifdef RN_AIR_STITCHING_UUID
    Dl_info image;
    if (!translate_sym || abi_ver_sym || !dladdr(translate_sym, &image) ||
        !rn_air_macho_has_uuid(image.dli_fbase, RN_AIR_STITCHING_UUID)) {
        snprintf(err, errlen, "AIR ABI mismatch: expected stitching/516064e %s", RN_AIR_STITCHING_UUID);
        dlclose(g_lib);
        g_lib = NULL;
        return 1;
    }
    g_abi_layout = RN_AIR_ABI_LEGACY_60;
#else
    (void)abi_ver_sym;
    g_abi_layout = RN_AIR_ABI_NATIVE;
#endif
    // tools next to the library, if any
    static const char *const tools[][2] = {{"METAL2VULKAN_LLVM_DIS", "llvm-dis"}, {"METAL2VULKAN_SPIRV_VAL", "spirv-val"}};
    for (unsigned i = 0; i < 2; i++) {
        char tp[1024];
        snprintf(tp, sizeof(tp), "%s/%s", dir, tools[i][1]);
        if (!getenv(tools[i][0]) && access(tp, X_OK) == 0) setenv(tools[i][0], tp, 0);
    }
    g_translate = (translate_stage_fn)translate_sym;
    g_translate_fc = (translate_fc_fn)dlsym(g_lib, "rn_air_translate_stage_fc");
    g_translate_tg = (translate_tg_fn)dlsym(g_lib, "rn_air_translate_stage_tg");
    g_free = (free_fn)dlsym(g_lib, "rn_air_free");
    g_stitch = (stitch_fn)dlsym(g_lib, "rn_air_stitch");
    g_stitch_function = (stitch_function_fn)dlsym(g_lib, "rn_air_stitch_function");
    g_link_visible = (link_visible_fn)dlsym(g_lib, "rn_air_link_visible");
    g_link_runtime = (link_visible_fn)dlsym(g_lib, "rn_air_link_runtime");
    g_arg_layout = (arg_layout_fn)dlsym(g_lib, "rn_air_argument_layout");
    g_raster_samples = dlsym(g_lib, "rn_air_raster_samples_supported") != NULL;
    if (!g_translate || !g_free) {
        snprintf(err, errlen, "%s does not export rn_air_translate_stage and rn_air_free", path);
        g_translate = NULL;
        g_free = NULL;
        g_abi_layout = RN_AIR_ABI_NATIVE;
        dlclose(g_lib);
        g_lib = NULL;
        return 1;
    }
    lib_stamp = lib_identity(path);
    return 0;
}

static int load(const char *dir, char *err, size_t errlen) {
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    int rc = load_locked(dir, err, errlen);
    pthread_mutex_unlock(&lock);
    return rc;
}

// ---------------------------------------------------------------------------------------------------------------------------------- translation cache
// Translating one function takes seconds (QuartzCore asks for a hundred specializations when WindowServer starts), so the result is kept on disk, keyed by a hash of everything that
// goes into it: the translator library (its build UUID), the stage, the entry, the bitcode and the function constants. Only successes are kept. The directory is the user's own cache
// directory (confstr), mode 0700, and is used only if it belongs to this user and nobody else can write it: SPIR-V from there goes to the GPU. RN_AIR_NO_CACHE=1 turns it off.
#define RN_CACHE_MAGIC 0x31434e52u            // "RNC1"
typedef struct { uint32_t magic; uint32_t info_size; uint64_t spirv_bytes; uint64_t key; } rn_cache_head;

static uint64_t fnv(uint64_t h, const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull; return h; }

static int dir_writable(const char *dir) {      // WindowServer's sandbox lets it stat and mkdir its cache directory but not create a file in it: only a file that can be made counts
    char probe[1100];
    snprintf(probe, sizeof(probe), "%s.probe.%d", dir, (int)getpid());
    const int fd = open(probe, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return 0;
    close(fd); unlink(probe);
    return 1;
}

static const char *cache_dir(void) {
    static char dir[1024];
    static int state;                              // 0 not tried, 1 usable, -1 or -2 (RN_AIR_CACHE_DIR not writable) not
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!state) {
        state = -1;
        char base[900];
        const char *forced = getenv("RN_AIR_CACHE_DIR");           // rn_air_warm: the cache of another process of this user, given as its prefix (a directory ending in '/', or the flat prefix)
        if (forced && !getenv("RN_AIR_NO_CACHE")) {
            snprintf(dir, sizeof(dir), "%s", forced);
            state = dir_writable(dir) ? 1 : -2;
        }
        if (state == -1 && !getenv("RN_AIR_NO_CACHE") && confstr(_CS_DARWIN_USER_CACHE_DIR, base, sizeof(base))) {
            snprintf(dir, sizeof(dir), "%sorg.rednavi.metal", base);
            mkdir(dir, 0700);
            struct stat st;
            strlcat(dir, "/", sizeof(dir));
            if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 022) && dir_writable(dir)) state = 1;
        }
        if (state == -1 && !getenv("RN_AIR_NO_CACHE")) {            // WindowServer's sandbox lets it neither write its user cache directory nor make a directory under /private/var/tmp, but it can make files there: the same cache as flat files named with a prefix (the owner and mode of each file are checked on load)
            snprintf(dir, sizeof(dir), "/private/var/tmp/rednavi-aircache-%d-", (int)geteuid());
            if (dir_writable(dir)) state = 1;
        }
        if (state < 0 && !getenv("RN_AIR_NO_CACHE")) {            // ExtensionKit sandboxes (e.g. Wallpaper.appex) block both user cache dir and /private/var/tmp writes, but allow container $TMPDIR
            const char *td = getenv("TMPDIR");
            if (td && td[0]) {
                snprintf(dir, sizeof(dir), "%s%srednavi-aircache-%d-", td, (td[strlen(td) - 1] == '/') ? "" : "/", (int)geteuid());
                if (dir_writable(dir)) state = 1;
            }
        }
    }
    const int ok = state > 0;
    pthread_mutex_unlock(&mu);
    return ok ? dir : NULL;
}
static char g_shared_cache_pfx[128];
static pthread_once_t g_shared_cache_once = PTHREAD_ONCE_INIT;
static void shared_cache_init(void) {
    snprintf(g_shared_cache_pfx, sizeof(g_shared_cache_pfx), "/private/var/tmp/rednavi-aircache-%d-", (int)geteuid());
}
static const char *shared_cache_prefix(void) {
    pthread_once(&g_shared_cache_once, shared_cache_init);
    return g_shared_cache_pfx;
}

// What identifies this build of the translator: the linker's UUID of the library (the same after the installer copies and signs it again, which changes its time and size on disk).
// It is read from the image this process has loaded, not from the file: the installer replaces the file while processes that loaded the old one keep translating, and those must not
// store the old translator's SPIR-V under the new translator's key. Without a UUID, the size and time of the file.
static uint64_t uuid_of_header(const struct mach_header_64 *mh) {
    if (!mh || mh->magic != MH_MAGIC_64) return 0;
    const uint8_t *cmds = (const uint8_t *)(mh + 1);
    for (size_t at = 0, i = 0; i < mh->ncmds && at + sizeof(struct load_command) <= mh->sizeofcmds; i++) {
        struct load_command lc; memcpy(&lc, cmds + at, sizeof(lc));
        if (lc.cmdsize < sizeof(lc) || at + lc.cmdsize > mh->sizeofcmds) break;
        if (lc.cmd == LC_UUID && lc.cmdsize >= sizeof(struct uuid_command)) return fnv(14695981039346656037ull, cmds + at + sizeof(lc), 16);
        at += lc.cmdsize;
    }
    return 0;
}
static uint64_t lib_identity(const char *path) {
    Dl_info di;
    uint64_t id = g_translate && dladdr((const void *)g_translate, &di) ? uuid_of_header((const struct mach_header_64 *)di.dli_fbase) : 0;
    struct stat st;
    if (!id) id = stat(path, &st) == 0 ? ((uint64_t)st.st_size << 20) ^ (uint64_t)st.st_mtimespec.tv_sec : 1;
    return id;
}
static uint64_t cache_key(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts) {
    if (!lib_stamp) {
        char path[1100];
        snprintf(path, sizeof(path), "%s/librn_air2spirv.dylib", dir ? dir : rn_vk_dir());
        lib_stamp = lib_identity(path);
    }
    uint64_t h = 14695981039346656037ull;
    h = fnv(h, &lib_stamp, sizeof(lib_stamp));
    const char *abi_tag = rn_air_abi_cache_tag(g_abi_layout);
    if (abi_tag) h = fnv(h, abi_tag, strlen(abi_tag) + 1);
    h = fnv(h, &stage, sizeof(stage));
    h = fnv(h, entry, strlen(entry) + 1);
    h = fnv(h, bitcode, bytes);
    for (unsigned i = 0; i < nconsts; i++) {
        h = fnv(h, &consts[i].index, sizeof(int32_t));
        if (consts[i].name) h = fnv(h, consts[i].name, strlen(consts[i].name) + 1);
        h = fnv(h, &consts[i].size, sizeof(uint32_t));
        h = fnv(h, consts[i].data, consts[i].size);
    }
    return h;
}

// Buffers handed out from the cache are malloc'd here, not by the translator: rn_air_free tells them apart.
static void **g_cached; static size_t g_ncached, g_capcached;
static pthread_mutex_t g_cmu = PTHREAD_MUTEX_INITIALIZER;
static void remember(void *p) {
    pthread_mutex_lock(&g_cmu);
    if (g_ncached == g_capcached) { g_capcached = g_capcached ? g_capcached * 2 : 64; g_cached = realloc(g_cached, g_capcached * sizeof(void *)); }
    g_cached[g_ncached++] = p;
    pthread_mutex_unlock(&g_cmu);
}
static int forget(void *p) {
    int found = 0;
    pthread_mutex_lock(&g_cmu);
    for (size_t i = 0; i < g_ncached; i++) if (g_cached[i] == p) { g_cached[i] = g_cached[--g_ncached]; found = 1; break; }
    pthread_mutex_unlock(&g_cmu);
    return found;
}

static int g_warming;                          // rn_air_warm_cache: a hit refreshes the file's time, so that rn_air_warm -p keeps it
static int cache_load(const char *cdir, uint64_t key, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes) {
    char path[1200];
    snprintf(path, sizeof(path), "%s%016llx.spv", cdir, (unsigned long long)key);
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 0;
    struct stat fst;
    if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_uid != geteuid() || (fst.st_mode & 022)) { close(fd); return 0; }
    rn_cache_head h;
    int ok = 0;
    uint32_t *buf = NULL;
    if (read(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) && h.magic == RN_CACHE_MAGIC && h.key == key && h.info_size == sizeof(*info) && h.spirv_bytes && h.spirv_bytes < (64u << 20) && !(h.spirv_bytes & 3)) {
        buf = malloc(h.spirv_bytes);
        if (buf && read(fd, info, sizeof(*info)) == (ssize_t)sizeof(*info) && read(fd, buf, h.spirv_bytes) == (ssize_t)h.spirv_bytes && buf[0] == 0x07230203u) ok = 1;
    }
    if (ok && g_warming) futimes(fd, NULL);
    close(fd);
    if (!ok) { free(buf); return 0; }
    remember(buf);
    *spirv = buf; *spirv_bytes = h.spirv_bytes;
    return 1;
}

static void cache_store(const char *cdir, uint64_t key, const rn_air_kernel_info *info, const uint32_t *spirv, size_t spirv_bytes) {
    char path[1200], tmp[1260];
    snprintf(path, sizeof(path), "%s%016llx.spv", cdir, (unsigned long long)key);
    snprintf(tmp, sizeof(tmp), "%s.%d.%p", path, (int)getpid(), (void *)&path);
    const mode_t mode = strncmp(cdir, "/private/var/tmp/", 17) == 0 ? 0644 : 0600;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, mode);
    if (fd < 0) return;
    if (mode == 0644) (void)fchmod(fd, 0644);
    rn_cache_head h = {RN_CACHE_MAGIC, (uint32_t)sizeof(*info), spirv_bytes, key};
    int ok = write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) && write(fd, info, sizeof(*info)) == (ssize_t)sizeof(*info) && write(fd, spirv, spirv_bytes) == (ssize_t)spirv_bytes;
    close(fd);
    if (ok) rename(tmp, path); else unlink(tmp);
}

// With the file /Users/Shared/rednavi-airmiss, each cache miss is written to /private/var/tmp/rednavi-airmiss-<uid>.log: what went into the key, part by part, to find the part that
// differs between two runs of the same program.
static void cache_miss_log(uint64_t key, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts) {
    static int on = -1; if (on < 0) on = access("/Users/Shared/rednavi-airmiss", F_OK) == 0;
    if (!on) return;
    char line[4096];
    size_t n = (size_t)snprintf(line, sizeof(line), "pid %d key %016llx stage %d entry %s bytes %zu bitcode %016llx consts %u", (int)getpid(), (unsigned long long)key, stage, entry, bytes,
                                (unsigned long long)fnv(14695981039346656037ull, bitcode, bytes), nconsts);
    for (unsigned i = 0; i < nconsts && n < sizeof(line) - 200; i++) {
        n += (size_t)snprintf(line + n, sizeof(line) - n, " [%d %s %u:", consts[i].index, consts[i].name ? consts[i].name : "", consts[i].size);
        for (unsigned b = 0; b < consts[i].size && b < 32; b++) n += (size_t)snprintf(line + n, sizeof(line) - n, "%02x", ((const uint8_t *)consts[i].data)[b]);
        n += (size_t)snprintf(line + n, sizeof(line) - n, "]");
    }
    char path[128];
    snprintf(path, sizeof(path), "/private/var/tmp/rednavi-airmiss-%d.log", (int)geteuid());
    const int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    line[n++] = '\n';
    if (write(fd, line, n) != (ssize_t)n) {}
    close(fd);
}

// ---------------------------------------------------------------------------------------------------------------------------------- recipes
// A new translator changes every key above, so after an update each function is translated again the first time it is asked for, in the caller's thread: WindowServer then spends
// seconds per pipeline at boot and the desktop glitches until the cache is full again. Next to each SPIR-V file the cache therefore keeps what produced it, without the translator's
// identity: <prefix>in-<input key>.rcp (stage, entry, constants, threadgroup lengths and the hash of the bitcode) and the bitcode itself once per content, <prefix>bc-<hash>.bc.
// rn_air_warm_cache translates every recipe of a cache again with the library installed now; the installer runs it (tools/rn_air_warm) before the new translator is used.
#define RN_RECIPE_MAGIC 0x31524e52u           // "RNR1"
typedef struct { uint32_t magic; int32_t stage; uint32_t nconsts, ntgs, entry_len; uint32_t pad; uint64_t bitcode_bytes, bitcode_hash; } rn_recipe_head;

static int write_whole(const char *path, const void *a, size_t an, const void *b, size_t bn) {   // through a temporary name, so a reader never sees half a file; 0 on success
    char tmp[1300];
    snprintf(tmp, sizeof(tmp), "%s.%d.%p", path, (int)getpid(), (void *)&tmp);
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return 1;
    const int ok = write(fd, a, an) == (ssize_t)an && (!bn || write(fd, b, bn) == (ssize_t)bn);
    close(fd);
    if (ok && rename(tmp, path) == 0) return 0;
    unlink(tmp);
    return 1;
}

static void recipe_store(const char *cdir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg_length *tgs, unsigned ntgs) {
    const uint64_t bh = fnv(14695981039346656037ull, bitcode, bytes);
    const size_t elen = strlen(entry) + 1;
    size_t n = elen + (size_t)ntgs * sizeof(*tgs);
    for (unsigned i = 0; i < nconsts; i++) n += 12 + (consts[i].name ? strlen(consts[i].name) + 1 : 0) + consts[i].size;
    uint8_t *body = malloc(n), *w = body;
    if (!body) return;
    memcpy(w, entry, elen); w += elen;
    for (unsigned i = 0; i < nconsts; i++) {
        const uint32_t nl = consts[i].name ? (uint32_t)strlen(consts[i].name) + 1 : 0;
        memcpy(w, &consts[i].index, 4); memcpy(w + 4, &nl, 4); memcpy(w + 8, &consts[i].size, 4); w += 12;
        if (nl) { memcpy(w, consts[i].name, nl); w += nl; }
        memcpy(w, consts[i].data, consts[i].size); w += consts[i].size;
    }
    if (ntgs) memcpy(w, tgs, (size_t)ntgs * sizeof(*tgs));
    rn_recipe_head h = {RN_RECIPE_MAGIC, stage, nconsts, ntgs, (uint32_t)elen, 0, bytes, bh};
    const uint64_t ik = fnv(fnv(14695981039346656037ull, &h, sizeof(h)), body, n);
    char path[1200];
    snprintf(path, sizeof(path), "%sbc-%016llx.bc", cdir, (unsigned long long)bh);
    struct stat st;
    if (stat(path, &st) != 0 || (uint64_t)st.st_size != bytes) write_whole(path, bitcode, bytes, NULL, 0);
    snprintf(path, sizeof(path), "%sin-%016llx.rcp", cdir, (unsigned long long)ik);
    if (stat(path, &st) != 0) write_whole(path, &h, sizeof(h), body, n);
    free(body);
}

// A file of the cache, read whole if it is this user's own and nobody else can write it (its contents go to the translator, its result to the GPU). NULL otherwise.
static void *read_own(const char *path, size_t *len) {
    const int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return NULL;
    struct stat st;
    void *p = NULL;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 022) && st.st_size > 0 && st.st_size < (256 << 20) && (p = malloc((size_t)st.st_size))) {
        if (read(fd, p, (size_t)st.st_size) == (ssize_t)st.st_size) *len = (size_t)st.st_size; else { free(p); p = NULL; }
    }
    close(fd);
    return p;
}

// One recipe translated again: 0 done (or already in the cache), 1 failed, 2 the recipe or its bitcode is unreadable.
static int recipe_run(const char *cdir, const char *path, char *err, size_t errlen) {
    size_t rl = 0, bl = 0;
    uint8_t *r = read_own(path, &rl);
    if (!r) return 2;
    rn_recipe_head h;
    int rc = 2;
    void *bc = NULL;
    rn_air_const *consts = NULL;
    rn_air_tg_length *tgs = NULL;
    if (rl < sizeof(h)) goto out;
    memcpy(&h, r, sizeof(h));
    if (h.magic != RN_RECIPE_MAGIC || h.entry_len == 0 || h.nconsts > 4096 || h.ntgs > 64) goto out;
    const uint8_t *p = r + sizeof(h), *end = r + rl;
    if ((size_t)(end - p) < h.entry_len || p[h.entry_len - 1]) goto out;
    const char *entry = (const char *)p; p += h.entry_len;
    consts = calloc(h.nconsts ? h.nconsts : 1, sizeof(*consts));
    if (!consts) goto out;
    for (unsigned i = 0; i < h.nconsts; i++) {
        uint32_t nl, sz;
        if (end - p < 12) goto out;
        memcpy(&consts[i].index, p, 4); memcpy(&nl, p + 4, 4); memcpy(&sz, p + 8, 4); p += 12;
        if ((size_t)(end - p) < (size_t)nl + sz || (nl && p[nl - 1])) goto out;
        consts[i].name = nl ? (const char *)p : NULL; p += nl;
        consts[i].size = sz; consts[i].data = p; p += sz;
    }
    if ((size_t)(end - p) != (size_t)h.ntgs * sizeof(*tgs)) goto out;
    if (h.ntgs && !(tgs = malloc(h.ntgs * sizeof(*tgs)))) goto out;
    if (h.ntgs) memcpy(tgs, p, h.ntgs * sizeof(*tgs));
    char bpath[1200];
    snprintf(bpath, sizeof(bpath), "%sbc-%016llx.bc", cdir, (unsigned long long)h.bitcode_hash);
    if (!(bc = read_own(bpath, &bl)) || bl != h.bitcode_bytes || fnv(14695981039346656037ull, bc, bl) != h.bitcode_hash) goto out;
    rn_air_kernel_info info;
    uint32_t *spv = NULL; size_t sb = 0;
    rc = rn_air_translate_stage_tg(NULL, h.stage, bc, bl, entry, consts, h.nconsts, tgs, h.ntgs, &info, &spv, &sb, err, errlen) ? 1 : 0;
    if (!rc) rn_air_free(spv, sb);
out:
    free(bc); free(tgs); free(consts); free(r);
    return rc;
}

int rn_air_warm_cache(unsigned part, unsigned nparts, unsigned *done, unsigned *failed, unsigned *bad) {
    const char *cdir = cache_dir();
    if (!cdir) return 1;
    g_warming = 1;
    char dpath[1024]; const char *base;
    snprintf(dpath, sizeof(dpath), "%s", cdir);
    char *slash = strrchr(dpath, '/');
    if (!slash) return 1;
    base = cdir + (slash - dpath) + 1;            // the flat prefix ("rednavi-aircache-88-"), or "" for a cache directory
    slash[1] = 0;
    const size_t bl = strlen(base);
    DIR *d = opendir(dpath);
    if (!d) return 1;
    unsigned idx = 0;
    for (struct dirent *e; (e = readdir(d));) {
        const size_t nl = strlen(e->d_name);
        if (nl < bl + 3 + 4 || strncmp(e->d_name, base, bl) || strncmp(e->d_name + bl, "in-", 3) || strcmp(e->d_name + nl - 4, ".rcp")) continue;
        if (nparts > 1 && idx++ % nparts != part) continue;
        char path[1300], err[512] = "";
        snprintf(path, sizeof(path), "%s%s", dpath, e->d_name);
        const int rc = recipe_run(cdir, path, err, sizeof(err));
        if (rc == 0) (*done)++;
        else if (rc == 1) { (*failed)++; fprintf(stderr, "%s: %s\n", e->d_name, err); }
        else (*bad)++;
    }
    closedir(d);
    return 0;
}

int rn_air_translate_stage(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    return rn_air_translate_stage_fc(dir, stage, bitcode, bytes, entry, NULL, 0, info, spirv, spirv_bytes, err, errlen);
}

int rn_air_translate_stage_fc(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    return rn_air_translate_stage_tg(dir, stage, bitcode, bytes, entry, consts, nconsts, NULL, 0, info, spirv, spirv_bytes, err, errlen);
}

static atomic_int g_running;
int rn_air_translations_running(void) { return atomic_load(&g_running); }

int rn_air_translate_stage_tg(const char *dir, int stage, const void *bitcode, size_t bytes, const char *entry, const rn_air_const *consts, unsigned nconsts, const rn_air_tg_length *tgs, unsigned ntgs, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    const char *cdir = cache_dir();
    const char *sdir = !getenv("RN_AIR_NO_CACHE") ? shared_cache_prefix() : NULL;
    uint64_t key = 0;
    if (cdir || sdir) {
        key = cache_key(dir, stage, bitcode, bytes, entry, consts, nconsts);
        for (unsigned i = 0; i < ntgs; i++) key = fnv(key, &tgs[i], sizeof(tgs[i]));   // each set of lengths is its own module
        if (cdir && cache_load(cdir, key, info, spirv, spirv_bytes)) { recipe_store(cdir, stage, bitcode, bytes, entry, consts, nconsts, tgs, ntgs); return 0; }   // a cache filled before recipes existed gets them too
        if (sdir && (!cdir || strcmp(sdir, cdir) != 0) && cache_load(sdir, key, info, spirv, spirv_bytes)) return 0;
        cache_miss_log(key, stage, bitcode, bytes, entry, consts, nconsts);
    }
    if (load(dir, err, errlen)) return 1;
    if (nconsts && !g_translate_fc) { snprintf(err, errlen, "the AIR translator library has no rn_air_translate_stage_fc (function constants)"); return 1; }
    if (ntgs && !g_translate_tg) { snprintf(err, errlen, "the AIR translator library has no rn_air_translate_stage_tg (threadgroup lengths)"); return 1; }
    atomic_fetch_add(&g_running, 1);
    const int rc = ntgs ? g_translate_tg((unsigned)stage, bitcode, bytes, entry, consts, nconsts, tgs, ntgs, info, spirv, spirv_bytes, err, errlen)
                 : nconsts ? g_translate_fc((unsigned)stage, bitcode, bytes, entry, consts, nconsts, info, spirv, spirv_bytes, err, errlen)
                           : g_translate((unsigned)stage, bitcode, bytes, entry, info, spirv, spirv_bytes, err, errlen);
    atomic_fetch_sub(&g_running, 1);
    if (!rc && g_abi_layout == RN_AIR_ABI_LEGACY_60 && rn_air_expand_legacy60(info)) {
        g_free(*spirv, *spirv_bytes);
        *spirv = NULL;
        *spirv_bytes = 0;
        snprintf(err, errlen, "invalid legacy AIR binding count");
        return 1;
    }
    if (!rc && cdir) { cache_store(cdir, key, info, *spirv, *spirv_bytes); recipe_store(cdir, stage, bitcode, bytes, entry, consts, nconsts, tgs, ntgs); }
    if (!rc && getenv("RN_DUMP_SPV_ALL")) {           // debugging: every module this process translates, as <dir>/<entry>.spv
        char path[1100]; snprintf(path, sizeof(path), "%s/%s.spv", getenv("RN_DUMP_SPV_ALL"), entry);
        FILE *f = fopen(path, "wb"); if (f) { fwrite(*spirv, 1, *spirv_bytes, f); fclose(f); }
    }
    return rc;
}

int rn_air_raster_samples_supported(void) {
    char err[256];
    return !load(NULL, err, sizeof(err)) && g_raster_samples;
}

int rn_air_translate(const char *dir, const void *bitcode, size_t bytes, const char *entry, rn_air_kernel_info *info, uint32_t **spirv, size_t *spirv_bytes, char *err, size_t errlen) {
    return rn_air_translate_stage(dir, RN_AIR_KERNEL, bitcode, bytes, entry, info, spirv, spirv_bytes, err, errlen);
}

void rn_air_free(uint32_t *spirv, size_t bytes) {
    if (forget(spirv)) { free(spirv); return; }
    if (g_free) g_free(spirv, bytes);
}

int rn_air_stitch(const char *dir, const char *kernel, const rn_air_stitch_fn *fns, unsigned nfns, const rn_air_stitch_node *nodes, unsigned nnodes, char **text, size_t *text_bytes, char *err, size_t errlen) {
    if (load(dir, err, errlen)) return 1;
    if (!g_stitch) { snprintf(err, errlen, "the AIR translator library has no rn_air_stitch (function stitching)"); return 1; }
    return g_stitch(kernel, fns, nfns, nodes, nnodes, text, text_bytes, err, errlen);
}

void rn_air_stitch_free(char *text) { free(text); }

// The LLVM texts of DAG functions and linked kernels are kept on disk as the translations are (cache_dir, same checks), keyed by a hash of the translator build and every input:
// MetalPerformanceShaders asks for a new specialization of a convolution's DAG for each new tensor shape (Geekbench's Photo Filter about one a second, each stitched and linked
// in 100 ms or more on the thread that encodes), and the shapes are the same from run to run.
#define RN_TEXT_MAGIC 0x31544e52u             // "RNT1"
typedef struct { uint32_t magic; uint32_t pad; uint64_t bytes; uint64_t key; } rn_text_head;
static uint64_t text_key_start(const char *dir, uint32_t kind) {
    if (!lib_stamp) {
        char path[1100];
        snprintf(path, sizeof(path), "%s/librn_air2spirv.dylib", dir ? dir : rn_vk_dir());
        lib_stamp = lib_identity(path);
    }
    uint64_t h = fnv(14695981039346656037ull, &lib_stamp, sizeof(lib_stamp));
    return fnv(h, &kind, sizeof(kind));
}
static uint64_t fnv_str(uint64_t h, const char *s) { return s ? fnv(h, s, strlen(s) + 1) : fnv(h, "", 1); }
static uint64_t fnv_nodes(uint64_t h, const rn_air_stitch_node *nodes, unsigned nnodes) {
    for (unsigned i = 0; i < nnodes; i++) {
        h = fnv_str(h, nodes[i].name);
        h = fnv(h, &nodes[i].condition, sizeof(uint32_t));
        h = fnv(h, &nodes[i].nargs, sizeof(uint32_t));
        for (uint32_t j = 0; j < nodes[i].nargs; j++) {           // field by field: the struct has padding
            const rn_air_stitch_arg *a = &nodes[i].args[j];
            h = fnv(h, &a->kind, 4); h = fnv(h, &a->a, 4); h = fnv(h, &a->b, 8); h = fnv(h, &a->c, 4);
        }
        h = fnv(h, &nodes[i].ndeps, sizeof(uint32_t));
        if (nodes[i].ndeps) h = fnv(h, nodes[i].deps, sizeof(uint32_t) * nodes[i].ndeps);
    }
    return h;
}
static int text_load(const char *cdir, uint64_t key, char **text, size_t *text_bytes) {
    char path[1200];
    snprintf(path, sizeof(path), "%s%016llx.ll", cdir, (unsigned long long)key);
    const int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 0;
    struct stat fst;
    if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_uid != geteuid() || (fst.st_mode & 022)) { close(fd); return 0; }
    rn_text_head h;
    char *buf = NULL;
    int ok = 0;
    if (read(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) && h.magic == RN_TEXT_MAGIC && h.key == key && h.bytes && h.bytes < (64u << 20)) {
        buf = malloc(h.bytes + 1);
        if (buf && read(fd, buf, h.bytes) == (ssize_t)h.bytes) { buf[h.bytes] = 0; ok = 1; }
    }
    close(fd);
    if (!ok) { free(buf); return 0; }
    *text = buf; *text_bytes = h.bytes;
    return 1;
}
static void text_store(const char *cdir, uint64_t key, const char *text, size_t text_bytes) {
    char path[1200], tmp[1260];
    snprintf(path, sizeof(path), "%s%016llx.ll", cdir, (unsigned long long)key);
    snprintf(tmp, sizeof(tmp), "%s.%d.%p", path, (int)getpid(), (void *)&path);
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    const rn_text_head h = {RN_TEXT_MAGIC, 0, text_bytes, key};
    const int ok = write(fd, &h, sizeof(h)) == (ssize_t)sizeof(h) && write(fd, text, text_bytes) == (ssize_t)text_bytes;
    close(fd);
    if (!ok || rename(tmp, path) != 0) unlink(tmp);
}

int rn_air_stitch_function(const char *dir, const char *function, const rn_air_dag_fn *fns, unsigned nfns, const rn_air_stitch_node *nodes, unsigned nnodes, int output, char **text, size_t *text_bytes, char *err, size_t errlen) {
    const char *cdir = cache_dir();
    uint64_t key = 0;
    if (cdir) {
        key = fnv_str(text_key_start(dir, 1), function);
        for (unsigned i = 0; i < nfns; i++) {
            key = fnv_str(key, fns[i].name); key = fnv_str(key, fns[i].symbol);
            key = fnv(key, &fns[i].bytes, sizeof(size_t)); key = fnv(key, fns[i].bitcode, fns[i].bytes);
            key = fnv(key, &fns[i].nconsts, sizeof(uint32_t));
            for (uint32_t c = 0; c < fns[i].nconsts; c++) {
                const rn_air_const *k = &fns[i].consts[c];
                key = fnv(key, &k->index, sizeof(int32_t)); key = fnv_str(key, k->name);
                key = fnv(key, &k->size, sizeof(uint32_t)); key = fnv(key, k->data, k->size);
            }
        }
        key = fnv(fnv_nodes(key, nodes, nnodes), &output, sizeof(output));
        if (text_load(cdir, key, text, text_bytes)) return 0;
    }
    if (load(dir, err, errlen)) return 1;
    if (!g_stitch_function) { snprintf(err, errlen, "the AIR translator library has no rn_air_stitch_function (DAG functions)"); return 1; }
    const int rc = g_stitch_function(function, fns, nfns, nodes, nnodes, output, text, text_bytes, err, errlen);
    if (!rc && cdir) text_store(cdir, key, *text, *text_bytes);
    return rc;
}

int rn_air_link_runtime(const char *dir, const void *kernel, size_t bytes, const rn_air_stitch_fn *fns, unsigned nfns, char **text, size_t *text_bytes, char *err, size_t errlen) {
    const char *cdir = cache_dir();
    uint64_t key = 0;
    if (cdir) {
        key = fnv(fnv(text_key_start(dir, 2), &bytes, sizeof(bytes)), kernel, bytes);
        for (unsigned i = 0; i < nfns; i++) { key = fnv_str(key, fns[i].name); key = fnv(key, &fns[i].bytes, sizeof(size_t)); key = fnv(key, fns[i].bitcode, fns[i].bytes); }
        if (text_load(cdir, key, text, text_bytes)) return 0;
    }
    if (load(dir, err, errlen)) return 1;
    if (!g_link_runtime) return rn_air_link_visible(dir, kernel, bytes, fns, nfns, text, text_bytes, err, errlen);
    const int rc = g_link_runtime(kernel, bytes, fns, nfns, text, text_bytes, err, errlen);
    if (!rc && cdir) text_store(cdir, key, *text, *text_bytes);
    return rc;
}

int rn_air_argument_layout(const char *dir, const void *bitcode, size_t bytes, const char *entry, uint32_t buffer_index, rn_air_arg_layout *out, char *err, size_t errlen) {
    if (load(dir, err, errlen)) return 1;
    if (!g_arg_layout) { snprintf(err, errlen, "the AIR translator library has no rn_air_argument_layout (argument buffers)"); return 1; }
    return g_arg_layout(bitcode, bytes, entry, buffer_index, out, err, errlen);
}

int rn_air_link_visible(const char *dir, const void *kernel, size_t bytes, const rn_air_stitch_fn *fns, unsigned nfns, char **text, size_t *text_bytes, char *err, size_t errlen) {
    if (load(dir, err, errlen)) return 1;
    if (!g_link_visible) { snprintf(err, errlen, "the AIR translator library has no rn_air_link_visible (linked functions)"); return 1; }
    return g_link_visible(kernel, bytes, fns, nfns, text, text_bytes, err, errlen);
}
