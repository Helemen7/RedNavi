// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host tests for the admission policy of the Metal plug-in (RedNaviMTL/rn_admission.c):
// the Chromium GPU process rule and its place below every path that refuses a process.
#define _POSIX_C_SOURCE 200809L // getpid()
#include "rn_admission.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GPU_ARG "--type=gpu-process"

static void test_argv_match(void) {
    // The shape Chromium and Electron give their GPU process: the type first, under a helper name.
    const char *const first[] = {"Devin Helper", GPU_ARG, "--user-data-dir=/tmp/x", "--shared-files", NULL};
    assert(rn_argv_is_chromium_gpu_process(4, first));
    assert(rn_argv_is_chromium_gpu_process(2, first));
    const char *const middle[] = {"tool", "--verbose", GPU_ARG, "--shared-files", NULL};
    assert(rn_argv_is_chromium_gpu_process(4, middle));
    const char *const last[] = {"tool", "--verbose", "", GPU_ARG, NULL};
    assert(rn_argv_is_chromium_gpu_process(4, last));
    assert(!rn_argv_is_chromium_gpu_process(3, last));   // argc ends the scan before the argument

    // Processes without it: a plain program, and the other process types of Chromium.
    const char *const plain[] = {"Finder", NULL};
    assert(!rn_argv_is_chromium_gpu_process(1, plain));
    const char *const tool[] = {"tool", "--verbose", "file.txt", NULL};
    assert(!rn_argv_is_chromium_gpu_process(3, tool));
    const char *const renderer[] = {"Devin Helper (Renderer)", "--type=renderer", "--shared-files", NULL};
    assert(!rn_argv_is_chromium_gpu_process(3, renderer));
    const char *const utility[] = {"Devin Helper", "--type=utility", "--utility-sub-type=network.mojom.NetworkService", NULL};
    assert(!rn_argv_is_chromium_gpu_process(3, utility));

    // Only the exact argument counts.
    const char *const nearMisses[] = {
        "tool",
        "--type=gpu-process-foo",
        "--type=gpu-processes",
        "--type=gpu-proces",
        "--type=gpu",
        "--type=",
        "--type",
        "gpu-process",
        "-type=gpu-process",
        "---type=gpu-process",
        " --type=gpu-process",
        "--type=gpu-process ",
        "--type=gpu-process\n",
        "--TYPE=GPU-PROCESS",
        "--type=GPU-process",
        "x--type=gpu-process",
        "--type=gpu-process=1",
        "--type=gpu-process,renderer",
        "--other=--type=gpu-process",
        "",
        NULL,
    };
    const int nearMissCount = (int)(sizeof(nearMisses) / sizeof(nearMisses[0])) - 1;
    assert(!rn_argv_is_chromium_gpu_process(nearMissCount, nearMisses));
    for (int i = 1; i < nearMissCount; i++) {
        const char *const one[] = {"tool", nearMisses[i], NULL};
        assert(!rn_argv_is_chromium_gpu_process(2, one));
    }

    // argv[0] is the executable, whatever it is called.
    const char *const named[] = {GPU_ARG, NULL};
    assert(!rn_argv_is_chromium_gpu_process(1, named));
    const char *const namedWithArgs[] = {GPU_ARG, "--type=renderer", NULL};
    assert(!rn_argv_is_chromium_gpu_process(2, namedWithArgs));
    const char *const namedAndArgument[] = {GPU_ARG, GPU_ARG, NULL};
    assert(rn_argv_is_chromium_gpu_process(2, namedAndArgument));
}

static void test_argv_null_and_empty(void) {
    const char *const gpu[] = {"Devin Helper", GPU_ARG, NULL};
    assert(!rn_argv_is_chromium_gpu_process(0, NULL));
    assert(!rn_argv_is_chromium_gpu_process(2, NULL));
    assert(!rn_argv_is_chromium_gpu_process(INT_MAX, NULL));
    assert(!rn_argv_is_chromium_gpu_process(0, gpu));
    assert(!rn_argv_is_chromium_gpu_process(1, gpu));
    assert(!rn_argv_is_chromium_gpu_process(-1, gpu));
    assert(!rn_argv_is_chromium_gpu_process(INT_MIN, gpu));

    const char *const empty[] = {NULL};
    assert(!rn_argv_is_chromium_gpu_process(0, empty));
    assert(!rn_argv_is_chromium_gpu_process(1, empty));
    assert(!rn_argv_is_chromium_gpu_process(INT_MAX, empty));

    // A NULL entry is the end of the arguments, also when argc claims more:
    // what follows it in a real process is the environment.
    const char *const terminated[] = {"tool", "--verbose", NULL, GPU_ARG, NULL};
    assert(!rn_argv_is_chromium_gpu_process(4, terminated));
    assert(!rn_argv_is_chromium_gpu_process(INT_MAX, terminated));
    const char *const noName[] = {NULL, GPU_ARG, NULL};
    assert(!rn_argv_is_chromium_gpu_process(2, noName));
    assert(!rn_argv_is_chromium_gpu_process(INT_MAX, noName));
}

static void test_argv_bounds(void) {
    // More arguments than the scan reads.
    enum { total = RN_ARGV_SCAN_MAX + 64 };
    const char **many = calloc((size_t)total + 1, sizeof(*many));
    assert(many);
    for (int i = 0; i < total; i++) many[i] = "--flag";
    assert(!rn_argv_is_chromium_gpu_process(total, many));
    assert(!rn_argv_is_chromium_gpu_process(INT_MAX, many));
    many[RN_ARGV_SCAN_MAX - 1] = GPU_ARG;   // the last entry the scan reads
    assert(rn_argv_is_chromium_gpu_process(total, many));
    assert(!rn_argv_is_chromium_gpu_process(RN_ARGV_SCAN_MAX - 1, many));
    many[RN_ARGV_SCAN_MAX - 1] = "--flag";
    many[RN_ARGV_SCAN_MAX] = GPU_ARG;       // the first one it does not
    assert(!rn_argv_is_chromium_gpu_process(total, many));
    assert(!rn_argv_is_chromium_gpu_process(INT_MAX, many));
    many[total - 1] = GPU_ARG;
    assert(!rn_argv_is_chromium_gpu_process(total, many));
    many[1] = GPU_ARG;
    assert(rn_argv_is_chromium_gpu_process(total, many));
    free(many);

    // One argument of a megabyte: compared, not walked to its end.
    enum { longLength = 1 << 20 };
    char *longArgument = malloc((size_t)longLength + 1);
    assert(longArgument);
    memset(longArgument, 'a', longLength);
    longArgument[longLength] = '\0';
    const char *withLong[] = {"tool", longArgument, NULL, NULL};
    assert(!rn_argv_is_chromium_gpu_process(2, withLong));
    memcpy(longArgument, GPU_ARG, strlen(GPU_ARG));   // it only begins like the argument
    assert(!rn_argv_is_chromium_gpu_process(2, withLong));
    withLong[2] = GPU_ARG;
    assert(rn_argv_is_chromium_gpu_process(3, withLong));
    free(longArgument);
}

// What rn_gate() of the plug-in hands the evaluator: a Chromium GPU process counts as a
// hit of the allowlist, and nothing else about the process changes.
static bool gate(bool offFile, bool envCompute, int bootGate, const char *name, int argc, const char *const *argv,
                 rn_shared_on_state sharedOn, rn_shared_on_state denyFile) {
    return rn_gate_eval_safe(offFile, envCompute, bootGate, rn_argv_is_chromium_gpu_process(argc, argv),
                             rn_is_boot_critical_daemon(name), sharedOn, denyFile);
}

static void test_gate_precedence(void) {
    const char *const gpu[] = {"Devin Helper", GPU_ARG, "--shared-files", NULL};
    const char *const renderer[] = {"Devin Helper (Renderer)", "--type=renderer", "--shared-files", NULL};
    const char *const browser[] = {"Devin", NULL};
    const rn_shared_on_state missing = RN_SHARED_ON_MISSING;
    static const int gates[] = {-1, 1, 2};
    const size_t gateCount = sizeof(gates) / sizeof(gates[0]);

    // Global admission is the default when rednavi_mtl_gate is unset (-1) or 2;
    // rednavi_mtl_gate=1 restricts admission to the allowlist + Chromium GPU rule.
    assert(gate(false, false, 1, "Devin Helper", 3, gpu, missing, missing));
    assert(gate(false, false, -1, "Devin Helper", 3, gpu, missing, missing));
    assert(gate(false, false, 1, "Devin Helper", 3, gpu, RN_SHARED_ON_DENIED, RN_SHARED_ON_DENIED));
    assert(gate(false, false, -1, "Devin Helper", 3, gpu, RN_SHARED_ON_DENIED, RN_SHARED_ON_DENIED));
    assert(gate(false, false, 1, "Devin Helper", 3, gpu, RN_SHARED_ON_UNLISTED, RN_SHARED_ON_UNLISTED));
    assert(gate(false, false, -1, "Devin Helper", 3, gpu, RN_SHARED_ON_UNLISTED, RN_SHARED_ON_UNLISTED));
    assert(gate(false, false, 1, "Some Other App Helper (GPU)", 3, gpu, missing, missing));

    // Under allowlist mode (rednavi_mtl_gate=1) non-GPU processes stay excluded;
    // under the global default (-1) they are admitted unless excluded by denylist/boot-critical policy.
    assert(!gate(false, false, 1, "Devin Helper (Renderer)", 3, renderer, missing, missing));
    assert(gate(false, false, -1, "Devin Helper (Renderer)", 3, renderer, missing, missing));
    assert(!gate(false, false, 1, "Devin", 1, browser, missing, missing));
    assert(gate(false, false, -1, "Devin", 1, browser, missing, missing));

    for (size_t i = 0; i < gateCount; i++) {
        const int bootGate = gates[i];
        // /Users/Shared/rednavi-off.
        assert(!gate(true, false, bootGate, "Devin Helper", 3, gpu, missing, missing));
        assert(!gate(true, true, bootGate, "Devin Helper", 3, gpu, RN_SHARED_ON_LISTED, missing));
        // /Users/Shared/rednavi-deny names the process, or excludes it with "!Name".
        assert(!gate(false, false, bootGate, "Devin Helper", 3, gpu, missing, RN_SHARED_ON_LISTED));
        assert(!gate(false, false, bootGate, "Devin Helper", 3, gpu, missing, RN_SHARED_ON_EXCLUDED));
        assert(!gate(false, true, bootGate, "Devin Helper", 3, gpu, RN_SHARED_ON_LISTED, RN_SHARED_ON_LISTED));
        // "!Name" in /Users/Shared/rednavi-on.
        assert(!gate(false, false, bootGate, "Devin Helper", 3, gpu, RN_SHARED_ON_EXCLUDED, missing));
        assert(!gate(false, true, bootGate, "Devin Helper", 3, gpu, RN_SHARED_ON_EXCLUDED, missing));
        // The login and authentication daemons.
        assert(!gate(false, false, bootGate, "loginwindow", 3, gpu, missing, missing));
        assert(!gate(false, false, bootGate, "SecurityAgent", 3, gpu, missing, missing));
        assert(!gate(false, false, bootGate, "efilogin-helper", 3, gpu, missing, missing));
        assert(!gate(false, false, bootGate, "Installer Progress", 3, gpu, RN_SHARED_ON_UNLISTED, missing));
    }
    // rednavi_mtl_gate=0.
    assert(!gate(false, false, 0, "Devin Helper", 3, gpu, missing, missing));
    assert(!gate(false, true, 0, "Devin Helper", 3, gpu, RN_SHARED_ON_LISTED, missing));

    // A deny file that cannot be read or parsed refuses nobody, as for a listed process.
    assert(gate(false, false, 1, "Devin Helper", 3, gpu, missing, RN_SHARED_ON_INVALID));
    assert(gate(false, false, 1, "Devin Helper", 3, gpu, missing, RN_SHARED_ON_DENIED));
    assert(gate(false, false, 1, "Devin Helper", 3, gpu, missing, RN_SHARED_ON_UNLISTED));
}

static void write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    assert(f);
    assert(fputs(text, f) >= 0);
    assert(fclose(f) == 0);
}

// The same precedence with the two files of /Users/Shared as the parser reads them.
static void test_gate_precedence_from_files(void) {
    const char *const gpu[] = {"Devin Helper", GPU_ARG, "--shared-files", NULL};
    char on[96], deny[96], absent[96];
    snprintf(on, sizeof(on), "/tmp/rednavi_admission_test_on_%ld.txt", (long)getpid());
    snprintf(deny, sizeof(deny), "/tmp/rednavi_admission_test_deny_%ld.txt", (long)getpid());
    snprintf(absent, sizeof(absent), "/tmp/rednavi_admission_test_absent_%ld.txt", (long)getpid());
    remove(absent);
    assert(rn_read_shared_on_state(absent, "Devin Helper") == RN_SHARED_ON_MISSING);

    write_file(deny, "# one process name per line\nDevin Helper\n");
    assert(rn_read_shared_on_state(deny, "Devin Helper") == RN_SHARED_ON_LISTED);
    assert(rn_read_shared_on_state(deny, "MiniMax Code Helper") == RN_SHARED_ON_UNLISTED);
    assert(!gate(false, false, 1, "Devin Helper", 3, gpu,
                 rn_read_shared_on_state(absent, "Devin Helper"), rn_read_shared_on_state(deny, "Devin Helper")));
    assert(!gate(false, false, -1, "Devin Helper", 3, gpu,
                 rn_read_shared_on_state(absent, "Devin Helper"), rn_read_shared_on_state(deny, "Devin Helper")));
    assert(gate(false, false, 1, "MiniMax Code Helper", 3, gpu,
                rn_read_shared_on_state(absent, "MiniMax Code Helper"), rn_read_shared_on_state(deny, "MiniMax Code Helper")));

    write_file(on, "WindowServer\n!Devin Helper\n");
    assert(rn_read_shared_on_state(on, "Devin Helper") == RN_SHARED_ON_EXCLUDED);
    assert(rn_read_shared_on_state(on, "MiniMax Code Helper") == RN_SHARED_ON_UNLISTED);
    assert(!gate(false, false, 1, "Devin Helper", 3, gpu,
                 rn_read_shared_on_state(on, "Devin Helper"), rn_read_shared_on_state(absent, "Devin Helper")));
    assert(!gate(false, false, -1, "Devin Helper", 3, gpu,
                 rn_read_shared_on_state(on, "Devin Helper"), rn_read_shared_on_state(absent, "Devin Helper")));
    assert(gate(false, false, 1, "MiniMax Code Helper", 3, gpu,
                rn_read_shared_on_state(on, "MiniMax Code Helper"), rn_read_shared_on_state(absent, "MiniMax Code Helper")));
    assert(gate(false, false, -1, "MiniMax Code Helper", 3, gpu,
                rn_read_shared_on_state(on, "MiniMax Code Helper"), rn_read_shared_on_state(absent, "MiniMax Code Helper")));

    remove(on);
    remove(deny);
}

int main(void) {
    assert(rn_is_game_category("public.app-category.games"));
    assert(rn_is_game_category("public.app-category.role-playing-games"));
    assert(!rn_is_game_category(NULL));
    assert(!rn_is_game_category("games"));
    assert(!rn_is_game_category("public.app-category.sports"));
    assert(!rn_is_game_category("public.app-category.games.helper"));
    test_argv_match();
    test_argv_null_and_empty();
    test_argv_bounds();
    test_gate_precedence();
    test_gate_precedence_from_files();
    printf("rn_admission_test: PASS\n");
    return 0;
}
