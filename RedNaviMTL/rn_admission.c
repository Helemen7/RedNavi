// SPDX-License-Identifier: BSD-3-Clause
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L // glibc exposes O_NOFOLLOW, O_CLOEXEC and fdopen under this feature macro
#endif
#include "rn_admission.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Admission allowlist and denylist files share the same bounded line format.
// Lines starting with '#' are comments. Lines starting with '!' exclude the
// named process (negation beats positive listing within the same file; a bare
// "!" line is malformed and rejects the file as RN_SHARED_ON_INVALID).
rn_shared_on_state rn_read_shared_on_state(const char *path, const char *name) {
    if (!path || !*path) return RN_SHARED_ON_MISSING;
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) return RN_SHARED_ON_MISSING;
        if (errno == EACCES || errno == EPERM) return RN_SHARED_ON_DENIED;
        return RN_SHARED_ON_INVALID;
    }
    enum { maxBytes = 32 * 1024 };
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > maxBytes) {
        close(fd);
        return RN_SHARED_ON_INVALID;
    }
    FILE *f = fdopen(fd, "r");
    if (!f) {
        close(fd);
        return RN_SHARED_ON_INVALID;
    }
    char line[128];
    size_t length = 0, bytes = 0;
    bool listed = false, excluded = false, any = false, valid = true;
    for (;;) {
        const int c = fgetc(f);
        if (c == 0 || (c != EOF && ++bytes > maxBytes)) { valid = false; break; }
        if (c != EOF && c != '\n') {
            if (length == sizeof(line) - 1) { valid = false; break; }
            line[length++] = (char)c;
            continue;
        }
        if (length && line[length - 1] == '\r') length--;
        line[length] = 0;
        if (strchr(line, '\r')) { valid = false; break; }
        if (length && line[0] != '#') {
            if (line[0] == '!') {
                if (length == 1) { valid = false; break; }
                any = true;
                if (name && !strcmp(line + 1, name)) excluded = true;
            } else {
                any = true;
                if (name && !strcmp(line, name)) listed = true;
            }
        }
        length = 0;
        if (c == EOF) { valid = !ferror(f); break; }
    }
    fclose(f);
    if (!valid) return RN_SHARED_ON_INVALID;
    if (excluded) return RN_SHARED_ON_EXCLUDED;
    if (listed) return RN_SHARED_ON_LISTED;
    return any ? RN_SHARED_ON_UNLISTED : RN_SHARED_ON_EMPTY;
}

int rn_parse_boot_arg_gate(const char *bootargs) {
    if (!bootargs) return -1;
    static const char kPrefix[] = "rednavi_mtl_gate=";
    const size_t plen = sizeof(kPrefix) - 1;
    int found = -1;
    for (const char *p = bootargs; *p;) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        const char *tok = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        const size_t tlen = (size_t)(p - tok);
        if (tlen == plen + 1 && strncmp(tok, kPrefix, plen) == 0) {
            const char v = tok[plen];
            if (v >= '0' && v <= '2') found = v - '0';
        }
    }
    return found;
}

bool rn_process_denied(rn_shared_on_state sharedOn, rn_shared_on_state denyFile) {
    return sharedOn == RN_SHARED_ON_EXCLUDED ||
           denyFile == RN_SHARED_ON_LISTED ||
           denyFile == RN_SHARED_ON_EXCLUDED;
}

bool rn_is_boot_critical_daemon(const char *process) {
    if (!process || !*process) return false;
    static const char *const kBootCritical[] = {
        "loginwindow",
        "SecurityAgent",
        "efilogin-helper",
        "Installer Progress",
    };
    for (size_t i = 0; i < sizeof(kBootCritical) / sizeof(kBootCritical[0]); i++) {
        if (!strcmp(process, kBootCritical[i])) return true;
    }
    return false;
}

bool rn_is_game_category(const char *category) {
    static const char prefix[] = "public.app-category.";
    static const char *const games[] = {
        "games", "action-games", "adventure-games", "arcade-games", "board-games",
        "card-games", "casino-games", "dice-games", "educational-games", "family-games",
        "kids-games", "music-games", "puzzle-games", "racing-games", "role-playing-games",
        "simulation-games", "sports-games", "strategy-games", "trivia-games", "word-games",
    };
    if (!category || strncmp(category, prefix, sizeof(prefix) - 1)) return false;
    for (size_t i = 0; i < sizeof(games) / sizeof(games[0]); ++i)
        if (!strcmp(category + sizeof(prefix) - 1, games[i])) return true;
    return false;
}

// Chromium starts its GPU process with the argument "--type=gpu-process", and
// the applications built on Chromium (Electron, CEF) do the same under helper
// names of their own. The argument tells the role where a list of names
// cannot. Only the exact argument counts, argv[0] is the executable and never
// an argument, and the scan ends at the first NULL entry or after
// RN_ARGV_SCAN_MAX entries.
bool rn_argv_is_chromium_gpu_process(int argc, const char *const *argv) {
    if (!argv || argc < 2 || !argv[0]) return false;
    const int count = argc < RN_ARGV_SCAN_MAX ? argc : RN_ARGV_SCAN_MAX;
    for (int i = 1; i < count && argv[i]; i++) {
        if (!strcmp(argv[i], "--type=gpu-process")) return true;
    }
    return false;
}

bool rn_gate_eval_request(bool offFilePresent, bool envCompute, const char *appRequest, int bootGate, bool inAllowlist,
                          bool isBootCritical, rn_shared_on_state sharedOn, rn_shared_on_state denyFile) {
    if (offFilePresent) return false;
    if (bootGate == 0) return false;
    if (rn_process_denied(sharedOn, denyFile)) return false;
    if (isBootCritical && !envCompute && sharedOn != RN_SHARED_ON_LISTED) return false;
    if (bootGate == 2 || bootGate < 0) return true;
    if (envCompute) return true;
    // A normal client may request Metal at launch, without the raw-SPIR-V
    // test override. Do not extend admission if its exclusion files cannot be read.
    if (appRequest && !strcmp(appRequest, "1") &&
        sharedOn != RN_SHARED_ON_DENIED && sharedOn != RN_SHARED_ON_INVALID &&
        denyFile != RN_SHARED_ON_DENIED && denyFile != RN_SHARED_ON_INVALID) return true;
    if (bootGate == 1) return inAllowlist || sharedOn == RN_SHARED_ON_LISTED;
    return false;
}

bool rn_gate_eval_safe(bool offFilePresent, bool envCompute, int bootGate, bool inAllowlist,
                       bool isBootCritical, rn_shared_on_state sharedOn, rn_shared_on_state denyFile) {
    return rn_gate_eval_request(offFilePresent, envCompute, NULL, bootGate, inAllowlist, isBootCritical, sharedOn, denyFile);
}

bool rn_gate_eval_ex(bool offFilePresent, bool envCompute, int bootGate, bool inAllowlist,
                     rn_shared_on_state sharedOn, rn_shared_on_state denyFile) {
    return rn_gate_eval_safe(offFilePresent, envCompute, bootGate, inAllowlist, false, sharedOn, denyFile);
}

bool rn_gate_eval(bool offFilePresent, bool envCompute, int bootGate, bool inAllowlist, rn_shared_on_state sharedOn) {
    return rn_gate_eval_ex(offFilePresent, envCompute, bootGate, inAllowlist, sharedOn, RN_SHARED_ON_MISSING);
}

void rn_normalize_process_name(const char *process, char *out, size_t cap) {
    if (!out || !cap) return;
    if (!process) { out[0] = '\0'; return; }
    // CoreSimulator decorates its Metal worker name with device/isolation text.
    if (!strncmp(process, "SimMetalHost (", 14)) {
        snprintf(out, cap, "%s", "SimMetalHost");
        return;
    }
    snprintf(out, cap, "%s", process);
}

static bool rn_sim_env_bool_key(const char *key) {
    static const char *const kAllowedBoolKeys[] = {
        "RN_MTL_ASYNC_FRAMES",
        "RN_MTL_IOSURFACE_HOST_IMPORT",
        "RN_MTL_GPU_SURFACE_SHARE",
        "RN_MTL_SURFACE_SEED",
        "RN_MTL_SURFACE_LOCK_CACHE",
        "RN_MTL_GPU_WRITEBACK",
        "RN_MTL_GPU_BLITS",
        "RN_MTL_NOCOPY_HOST_IMPORT",
        "RN_AIR_SIM_RESOURCE_CACHE",
        "RN_PROFILE_COMPOSITOR",
        "RN_DIAG",
        "RN_VIDEO_DISABLE",
        "RN_VT_BRIDGE_DISABLE",
    };
    for (size_t i = 0; i < sizeof(kAllowedBoolKeys) / sizeof(kAllowedBoolKeys[0]); i++) {
        if (!strcmp(key, kAllowedBoolKeys[i])) return true;
    }
    return false;
}

static bool rn_sim_env_trace_path_valid(const char *val) {
    static const char kPrefix[] = "/private/var/tmp/rednavi-";
    const size_t plen = sizeof(kPrefix) - 1;
    if (!val || strncmp(val, kPrefix, plen) != 0) return false;
    const size_t len = strlen(val);
    if (len <= plen || len > 256 || strstr(val, "..") != NULL) return false;
    for (size_t i = plen; i < len; i++) {
        const unsigned char c = (unsigned char)val[i];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// Strict typed parser for simulator worker environment config (ADA-010).
// Enforces regular file (no symlink), exact owner UID, no group/world write,
// bounded size, no NUL bytes, and an explicit allowlist of typed keys.
size_t rn_load_sim_env_file(const char *path, uid_t expected_uid, rn_env_setter_fn setter, void *ctx) {
    if (!path || !*path || !setter) return 0;
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != expected_uid ||
        (st.st_mode & (S_IWGRP | S_IWOTH)) != 0 || st.st_size <= 0 || st.st_size > 8192) {
        close(fd);
        return 0;
    }
    char text[8193];
    const ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0 || (off_t)n != st.st_size) return 0;
    if (memchr(text, '\0', (size_t)n) != NULL) return 0;
    text[n] = '\0';

    size_t applied = 0;
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = '\0';
        size_t llen = strlen(line);
        if (llen && line[llen - 1] == '\r') line[--llen] = '\0';
        if (!llen || llen > 512 || line[0] == '#' || strchr(line, '\r') != NULL) continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = line;
        char *val = eq + 1;
        size_t vlen = strlen(val);
        while (vlen && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) val[--vlen] = '\0';
        if (rn_sim_env_bool_key(key)) {
            if (strcmp(val, "0") == 0 || strcmp(val, "1") == 0) {
                setter(key, val, ctx);
                applied++;
            }
            continue;
        }
        if (strcmp(key, "RN_PROFILE_TRACE_FILE") == 0 && rn_sim_env_trace_path_valid(val)) {
            setter(key, val, ctx);
            applied++;
        }
    }
    return applied;
}
