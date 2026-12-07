// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Test of the VCN video queue through the user client (RN_SUBMIT_VCN): a decoder session create message and a destroy message, each sent by
// an IB in this process's own address space (a process VMID, translated by the MMHUB), as Linux's amdgpu_vcn_dec_sw_ring_test_ib builds them.
// Needs boot-arg rednavi_vcn=3 (the kext's VCN self test must have passed).
//
//     clang -O1 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation tools/rn_vcn_test.c -o rn_vcn_test
//     sudo ./rn_vcn_test
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../RedNavi/rn_uapi.h"

#define VA 0x200000000ull

static uint32_t submit(io_connect_t c, uint64_t ib, uint32_t dwords) {
    struct rn_uc_submit in;
    memset(&in, 0, sizeof(in));
    in.ib_va = ib; in.ib_dwords = dwords; in.flags = RN_SUBMIT_VCN;
    struct rn_uc_submit_result out = {0, 0};
    size_t outSize = sizeof(out);
    kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_SUBMIT, &in, sizeof(in), &out, &outSize);
    if (kr != KERN_SUCCESS) { printf("submit: 0x%x\n", kr); return 0; }
    return out.seq;
}

static int waitSeq(io_connect_t c, uint32_t seq) {
    struct rn_uc_wait_seq in = {seq, 2000};
    struct rn_uc_wait_seq_result out = {0, 0};
    size_t outSize = sizeof(out);
    kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_WAIT_SEQ, &in, sizeof(in), &out, &outSize);
    printf("  seq 0x%08x: kr 0x%x reached %u fence 0x%08x\n", seq, kr, out.reached, out.signaled);
    return kr == KERN_SUCCESS && out.reached;
}

// The unified queue header (amdgpu_vcn_unified_ring_ib_header) and a decode buffer that points at a message; 43 dwords.
static uint32_t buildDecodeIb(volatile uint32_t *ib, uint64_t msg) {
    const uint32_t pack = 33 + 4 + 2;
    uint32_t n = 0;
    ib[n++] = 0x10; ib[n++] = 0x30000002; n++; ib[n++] = pack;
    ib[n++] = 0x10; ib[n++] = 0x30000001; ib[n++] = 3; ib[n++] = pack * 4;
    ib[n++] = 33 * 4 + 8; ib[n++] = 1;
    ib[n++] = 1; ib[n++] = (uint32_t)(msg >> 32); ib[n++] = (uint32_t)msg;
    for (; n < 43; n++) ib[n] = 0;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < pack; i++) sum += ib[4 + i];
    ib[2] = sum;
    return 43;
}

int main(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) { printf("no RedNaviProbe\n"); return 1; }
    io_connect_t c = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &c);
    if (kr != KERN_SUCCESS) { printf("IOServiceOpen: 0x%x\n", kr); return 1; }
    struct rn_uc_bo_create bc = {0x10000, 0, 0};
    struct rn_uc_bo_info bi;
    size_t biSize = sizeof(bi);
    if ((kr = IOConnectCallStructMethod(c, RN_UC_BO_CREATE, &bc, sizeof(bc), &bi, &biSize)) != KERN_SUCCESS) { printf("bo: 0x%x\n", kr); return 1; }
    mach_vm_address_t addr = 0; mach_vm_size_t len = 0;
    if ((kr = IOConnectMapMemory64(c, bi.handle, mach_task_self(), &addr, &len, kIOMapAnywhere)) != KERN_SUCCESS) { printf("map: 0x%x\n", kr); return 1; }
    volatile uint32_t *cpu = (volatile uint32_t *)(uintptr_t)addr;
    struct rn_uc_va_map vm = {bi.handle, 0, VA, 0, 0x10000};
    if ((kr = IOConnectCallStructMethod(c, RN_UC_VA_MAP, &vm, sizeof(vm), NULL, NULL)) != KERN_SUCCESS) { printf("va map: 0x%x\n", kr); return 1; }
    memset((void *)cpu, 0, 0x10000);
    // the messages (amdgpu_vcn_dec_get_create_msg / _destroy_msg, handle 1, 1920x1088) at +0x1000 and +0x2000, the IBs at +0x4000 and +0x5000
    const uint32_t create[14] = {0x28, 0x38, 1, 0, 1, 0, 1, 0x28, 0x10, 0, 7, 0, 0x780, 0x440};
    const uint32_t destroy[6] = {0x28, 0x18, 0, 2, 1, 0};
    for (int i = 0; i < 14; i++) cpu[0x1000 / 4 + i] = create[i];
    for (int i = 0; i < 6; i++) cpu[0x2000 / 4 + i] = destroy[i];
    const uint32_t d1 = buildDecodeIb(cpu + 0x4000 / 4, VA + 0x1000);
    const uint32_t d2 = buildDecodeIb(cpu + 0x5000 / 4, VA + 0x2000);
    __sync_synchronize();
    int ok = 1;
    printf("decoder create:\n");
    uint32_t s = submit(c, VA + 0x4000, d1);
    ok &= s && waitSeq(c, s);
    printf("decoder destroy:\n");
    s = submit(c, VA + 0x5000, d2);
    ok &= s && waitSeq(c, s);
    printf("%s\n", ok ? "PASS" : "FAIL");
    IOServiceClose(c);
    return ok ? 0 : 1;
}
