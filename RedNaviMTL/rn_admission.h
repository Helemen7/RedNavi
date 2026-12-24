// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

typedef enum {
    RN_SHARED_ON_MISSING = 0,
    RN_SHARED_ON_DENIED,
    RN_SHARED_ON_EMPTY,
    RN_SHARED_ON_LISTED,
    RN_SHARED_ON_UNLISTED,
    RN_SHARED_ON_INVALID,
    RN_SHARED_ON_EXCLUDED,
} rn_shared_on_state;

typedef void (*rn_env_setter_fn)(const char *key, const char *value, void *ctx);

// How many argv entries rn_argv_is_chromium_gpu_process() reads, argv[0] included.
#define RN_ARGV_SCAN_MAX 256

rn_shared_on_state rn_read_shared_on_state(const char *path, const char *name);
int rn_parse_boot_arg_gate(const char *bootargs);
bool rn_process_denied(rn_shared_on_state sharedOn, rn_shared_on_state denyFile);
bool rn_is_boot_critical_daemon(const char *process);
bool rn_is_game_category(const char *category);
bool rn_argv_is_chromium_gpu_process(int argc, const char *const *argv);
bool rn_gate_eval_request(bool offFilePresent, bool envCompute, const char *appRequest, int bootGate, bool inAllowlist,
                          bool isBootCritical, rn_shared_on_state sharedOn, rn_shared_on_state denyFile);
bool rn_gate_eval_safe(bool offFilePresent, bool envCompute, int bootGate, bool inAllowlist,
                       bool isBootCritical, rn_shared_on_state sharedOn, rn_shared_on_state denyFile);
bool rn_gate_eval_ex(bool offFilePresent, bool envCompute, int bootGate, bool inAllowlist,
                     rn_shared_on_state sharedOn, rn_shared_on_state denyFile);
bool rn_gate_eval(bool offFilePresent, bool envCompute, int bootGate, bool inAllowlist, rn_shared_on_state sharedOn);
void rn_normalize_process_name(const char *process, char *out, size_t cap);
size_t rn_load_sim_env_file(const char *path, uid_t expected_uid, rn_env_setter_fn setter, void *ctx);
