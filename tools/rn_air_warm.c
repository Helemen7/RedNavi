// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// rn_air_warm: fills a translation cache of the Metal plug-in for the translator library installed now, from the recipes the plug-in keeps next to each SPIR-V file (RedNaviMTL/rn_air.c).
// Without it, the first boot after a new librn_air2spirv.dylib translates every shader again inside WindowServer, seconds each, and the desktop glitches until that is done.
// Run it as the user that owns the cache, with the cache's prefix:
//   sudo -u '#88' env RN_AIR_CACHE_DIR=/private/var/tmp/rednavi-aircache-88- rn_air_warm [-j N] [-p]
// It lives next to the translator in the bundle's vk folder and loads the library from there. -j N translates in N processes; -p then removes the SPIR-V files this run did not
// write (after a translator update they belong to the old one).
#include "rn_air.h"
#include "rn_vk.h"
#include <dirent.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

const char *rn_vk_dir(void) {                     // the folder of this executable (the plug-in's own version looks for its bundle)
    static char dir[1024];
    if (!dir[0]) {
        const char *e = getenv("RN_VK_DIR");
        uint32_t n = sizeof(dir);
        if (e) snprintf(dir, sizeof(dir), "%s", e);
        else if (_NSGetExecutablePath(dir, &n) == 0) { char *s = strrchr(dir, '/'); if (s) *s = 0; }
    }
    return dir;
}

static void prune(const char *prefix, time_t before) {
    char dpath[1024];
    snprintf(dpath, sizeof(dpath), "%s", prefix);
    char *slash = strrchr(dpath, '/');
    if (!slash) return;
    const char *base = prefix + (slash - dpath) + 1;
    slash[1] = 0;
    const size_t bl = strlen(base);
    DIR *d = opendir(dpath);
    if (!d) return;
    unsigned n = 0;
    for (struct dirent *e; (e = readdir(d));) {
        const size_t nl = strlen(e->d_name);
        if (nl < bl + 4 || strncmp(e->d_name, base, bl) || strcmp(e->d_name + nl - 4, ".spv")) continue;
        char path[1300]; struct stat st;
        snprintf(path, sizeof(path), "%s%s", dpath, e->d_name);
        if (lstat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() && st.st_mtime < before && unlink(path) == 0) n++;
    }
    closedir(d);
    printf("removed %u SPIR-V files of an older translator\n", n);
}

int main(int argc, char **argv) {
    unsigned jobs = 1; int pr = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-j") && i + 1 < argc) jobs = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "-p")) pr = 1;
        else { fprintf(stderr, "usage: RN_AIR_CACHE_DIR=<prefix> %s [-j N] [-p]\n", argv[0]); return 2; }
    }
    const char *prefix = getenv("RN_AIR_CACHE_DIR");
    if (!prefix || !*prefix) { fprintf(stderr, "RN_AIR_CACHE_DIR is not set\n"); return 2; }
    if (jobs < 1) jobs = 1;
    if (jobs > 16) jobs = 16;
    const time_t t0 = time(NULL);
    while (time(NULL) == t0) usleep(50000);       // file times have a resolution of one second: what was written before is older than start, what this run writes is not
    const time_t start = time(NULL);
    unsigned done = 0, failed = 0, bad = 0;
    int fds[16][2];
    pid_t pids[16];
    for (unsigned k = 0; k < jobs; k++) {         // each process loads the translator on its own (fork before any library is loaded)
        if (pipe(fds[k])) return 1;
        pids[k] = fork();
        if (pids[k] == 0) {
            unsigned c[3] = {0, 0, 0};
            const int rc = rn_air_warm_cache(k, jobs, &c[0], &c[1], &c[2]);
            if (write(fds[k][1], c, sizeof(c)) != (ssize_t)sizeof(c)) {}
            _exit(rc ? 1 : 0);
        }
        close(fds[k][1]);
    }
    int ok = 1;
    for (unsigned k = 0; k < jobs; k++) {
        unsigned c[3] = {0, 0, 0}; int status = 0;
        if (read(fds[k][0], c, sizeof(c)) != (ssize_t)sizeof(c)) ok = 0;
        close(fds[k][0]);
        waitpid(pids[k], &status, 0);
        if (!WIFEXITED(status) || WEXITSTATUS(status)) ok = 0;
        done += c[0]; failed += c[1]; bad += c[2];
    }
    printf("%s: %u translated, %u failed, %u unreadable recipes, %ld s\n", prefix, done, failed, bad, (long)(time(NULL) - start));
    if (!ok) { fprintf(stderr, "a warm-up process failed (no usable cache, or it crashed): nothing removed\n"); return 1; }
    if (pr && done) prune(prefix, start);
    return 0;
}
