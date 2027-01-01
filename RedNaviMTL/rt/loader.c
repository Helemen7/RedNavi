// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Helemen7

// The executable of a bundle that holds both plug-ins while the one over metal2vulkan-runtime grows: compute.m's, beside this file as RedNaviMTLDriver.old, and the new one, a whole
// bundle in Resources/rt.bundle. Each process gets one of them. The new one goes to WindowServer while the file RN_SWITCH exists (root's to make: `rm` it and restart
// to go back), and to every other process that starts while RN_SWITCH_APPS does. RN_RT_USE=1 or 0 decides for one process, for tests.
//
// WindowServer starts again after a crash, so a plug-in it cannot live with would be a screen that never comes. Each start with the new one is counted in RN_STARTS, and the count is
// taken away once WindowServer has lived for RN_LIVED seconds; after RN_TRIES starts that did not, or where the count cannot be kept, it gets the old one. A screen that is alive
// but wrong is not seen from here. RN_LIVED is short on purpose: a Mac restarted twice soon after the login window came up must not lose the new plug-in, which happened at 120.
// The count stays used up until somebody takes the file away (install.sh of a release does).
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define RN_SWITCH "/Library/GPUBundles/rednavi-rt-on"
#define RN_SWITCH_APPS "/Library/GPUBundles/rednavi-rt-apps"
#define RN_TRIES 2
#define RN_LIVED 45

static void rn_starts_path(char *out, size_t cap) {
    snprintf(out, cap, "/private/var/tmp/rednavi-rt-starts-%u", (unsigned)getuid());
}

static int rn_count_start(const char *starts) {      // 0: go ahead
    const int fd = open(starts, O_RDWR | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (fd < 0) return -1;
    (void)fchmod(fd, 0666);
    struct stat s;
    const int ok = !fstat(fd, &s) && s.st_size < RN_TRIES && write(fd, "x", 1) == 1 && !fsync(fd);
    close(fd);
    return ok ? 0 : -1;
}

__attribute__((constructor)) static void rn_choose(void) {
    Dl_info here;
    char path[PATH_MAX], folder[PATH_MAX], contents[PATH_MAX], chosen[PATH_MAX], starts[96];
    if (!dladdr((const void *)rn_choose, &here) || !here.dli_fname || strlcpy(path, here.dli_fname, sizeof path) >= sizeof path || !dirname_r(path, folder) || !dirname_r(folder, contents)) return;
    rn_starts_path(starts, sizeof starts);
    const char *forced = getenv("RN_RT_USE");
    const int ws = strcmp(getprogname(), "WindowServer") == 0;
    const int server = !forced && ws && access(RN_SWITCH, F_OK) == 0 && rn_count_start(starts) == 0;
    const int app = !forced && !ws && access(RN_SWITCH_APPS, F_OK) == 0;
    if (server || app || (forced && forced[0] == '1')) {
        snprintf(chosen, sizeof chosen, "%s/Resources/rt.bundle/Contents/MacOS/RedNaviMTLDriver", contents);
        if (dlopen(chosen, RTLD_NOW | RTLD_LOCAL)) {
            if (server) {
                char *saved = strdup(starts);
                if (saved) {
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, RN_LIVED * (int64_t)NSEC_PER_SEC),
                                   dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                        truncate(saved, 0);
                        free(saved);
                    });
                }
            }
            return;
        }
        fprintf(stderr, "RedNavi: the new plug-in does not load: %s\n", dlerror());
    }
    snprintf(chosen, sizeof chosen, "%s/RedNaviMTLDriver.old", folder);
    if (!dlopen(chosen, RTLD_NOW | RTLD_LOCAL)) fprintf(stderr, "RedNavi: the plug-in does not load: %s\n", dlerror());
}
