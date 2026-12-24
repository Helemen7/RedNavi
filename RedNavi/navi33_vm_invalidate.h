// SPDX-License-Identifier: BSD-3-Clause
#ifndef REDNAVI_NAVI33_VM_INVALIDATE_H
#define REDNAVI_NAVI33_VM_INVALIDATE_H
// The TLB invalidation of one VMID on the GFXHUB, asked of the GFX firmware
// instead of the CPU. Host-only: it computes the request value and fills the
// scheduler frame. It never touches a register.
//
// Linux asks the firmware for it once the GFX runs: gmc_v11_0_flush_gpu_tlb()
// hands the request to amdgpu_gmc_fw_reg_write_reg_wait(), which on a card
// with a running MES becomes amdgpu_mes_reg_write_reg_wait() and a
// MESAPI__MISC frame that writes the request and waits for the acknowledge.
// The CPU path is the fallback for the time before the KIQ and the MES exist,
// and on Navi 33 it takes the translation unit of the hub and never gives it
// back (docs/NAVI33_NATIVE_BOOT_LADDER.md, 0.0.59).
#include <stdint.h>

#include "mes_v11_api_def.h"

namespace rn_navi33 { namespace vm_invalidate {

// The invalidate engine Linux uses for the GART is engine 17 (gmc_v11_0_flush_gpu_tlb:
// "Use register 17 for GART"). Which address that engine has on this chip is
// not a constant of this file: the gc_11_0_3 headers name the register at
// another address than the gc_11_0_0 headers, and the address of the segment
// it sits in comes from the IP discovery. The caller resolves both and hands
// the result in, the way Linux does (gmc_v11_0_flush_gpu_tlb passes
// SOC15_REG_OFFSET(GC, 0, regGCVM_INVALIDATE_ENG0_REQ) plus the distance
// between the invalidate engines to amdgpu_gmc_fw_reg_write_reg_wait).

// The fields of GCVM_INVALIDATE_ENG0_REQ (gc_11_0_3_sh_mask.h, lines 14119
// to 14136). The per VMID field is a bitmask of the VMIDs to invalidate.
constexpr uint32_t kPerVmidShift = 0;
constexpr uint32_t kPerVmidMask = 0x0000ffffu;
constexpr uint32_t kFlushTypeShift = 16;
constexpr uint32_t kFlushTypeMask = 0x00070000u;
constexpr uint32_t kInvalidateL2PtesMask = 0x00080000u;
constexpr uint32_t kInvalidateL2Pde0Mask = 0x00100000u;
constexpr uint32_t kInvalidateL2Pde1Mask = 0x00200000u;
constexpr uint32_t kInvalidateL2Pde2Mask = 0x00400000u;
constexpr uint32_t kInvalidateL1PtesMask = 0x00800000u;
constexpr uint32_t kClearProtectionFaultMask = 0x01000000u;

// The api status of a scheduler frame sits behind the header and the opcode,
// in dword 2 of the frame. The driver writes the address of the status word
// there before the frame goes out.
constexpr uint32_t kApiStatusDword = 2;

// The request for one VMID, the way gfxhub_v3_0_get_invalidate_req builds
// it: the VMID bit in the per VMID field, flush type 0 (the legacy per VMID
// mode), the five invalidate bits set, the fault status address kept.
constexpr uint32_t request(uint32_t vmid) {
    return ((1u << vmid) << kPerVmidShift) |
           (0u << kFlushTypeShift) |
           kInvalidateL2PtesMask | kInvalidateL2Pde0Mask |
           kInvalidateL2Pde1Mask | kInvalidateL2Pde2Mask |
           kInvalidateL1PtesMask |
           (0u & kClearProtectionFaultMask);
}

// The scheduler frame that asks the firmware to write the request into the
// request register and to wait until the acknowledge holds the VMID bit
// (mes_v11_0_misc_op, MES_MISC_OP_WRM_REG_WR_WAIT).
//
// The two offsets are absolute: the firmware writes the offset it is given
// into the register file of the hub, so it has to be the offset of the
// register in the whole aperture and not the offset inside the GC segment.
// Linux hands the firmware the same value (SOC15_REG_OFFSET(GC, 0,
// regGCVM_INVALIDATE_ENG0_REQ) plus the distance between the invalidate
// engines), and on this card that is the base of the segment from the IP
// discovery (0x1260 dwords) plus the offset of engine 17 inside it.
inline void fillFrame(union MESAPI__MISC *frame, uint32_t vmid,
                       uint32_t reqOffset, uint32_t ackOffset) {
    if (!frame) return;
    frame->header.type = MES_API_TYPE_SCHEDULER;
    frame->header.opcode = MES_SCH_API_MISC;
    frame->header.dwsize = API_FRAME_SIZE_IN_DWORDS;
    frame->opcode = MESAPI_MISC__WAIT_REG_MEM;
    frame->wait_reg_mem.op = WRM_OPERATION__WR_WAIT_WR_REG;
    frame->wait_reg_mem.reference = request(vmid);
    frame->wait_reg_mem.mask = 1u << vmid;
    frame->wait_reg_mem.reg_offset1 = reqOffset;
    frame->wait_reg_mem.reg_offset2 = ackOffset;
}

}} // namespace rn_navi33::vm_invalidate
#endif
