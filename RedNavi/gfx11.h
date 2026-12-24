// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// GC 11 memory hub and SDMA 6 bring-up written against the compat layer (struct rn_device, RREG32_SOC15). The sequences follow
// Linux: gfxhub_v3_0_gart_enable and sdma_v6_0_gfx_resume_instance / sdma_v6_0_ring_test_ring.
#ifndef REDNAVI_GFX11_H
#define REDNAVI_GFX11_H

#include <amd/rn_device.h>

#define RN_VRAM_MC_BASE 0x8000000000ull       // MC address of the start of VRAM on this card (MMHUB FB_LOCATION_BASE 0x8000)

struct rn_gmc {
    u64 fb_start, fb_end;                     // VRAM in MC addresses
    u64 gart_start, gart_end;                 // GART aperture (VMID 0 page table)
    u64 pt_vram_offset;                       // VRAM offset of the VMID 0 page table; rn_gfxhub_enable fills it with PTEs mapping
                                              // each GART page to the VRAM offset equal to its address (identity window)
    u64 scratch_vram_offset;                  // pages used as default and fault pages
    u64 dummy_vram_offset;
};

struct rn_sdma_result {
    u32 step;                                 // 0 = not started, higher = how far it got
    u32 rptr, wptr, f32_cntl, rb_cntl, value; // registers/memory read after the test
    u32 pre_value;                            // the target right after it was filled, to check the VRAM path itself
    u32 fault_status, fault_addr_lo, fault_addr_hi;   // GCVM_L2_PROTECTION_FAULT_*
    u32 sdma_status, sdma_status1, ctx_status;
    u32 version, cntl, power_cntl, checksum, freeze, chicken, program;   // is the block reachable at all?
    u32 ring0, ring3, rptr_shadow, wptr_shadow;                          // memory read back after the test
    int ok;
};

// Program counter start of the RS64 CP firmware, from the firmware headers (gfx_firmware_header_v2_0.ucode_start_addr_lo/hi).
struct rn_sdma_run_result {
    u32 rptr, wptr, rptr_shadow;
    u32 fault_status, fault_addr_lo, fault_addr_hi;   // GCVM_L2_PROTECTION_FAULT_*
    int ok;                                           // the read pointer reached the end of the packets
};

struct rn_kiq_result {
    u32 step;
    u32 kiq_active, kiq_rptr, kiq_wptr;           // the KIQ queue after the commands
    u32 map_active, map_pq_control, map_doorbell_ctl, map_rptr, map_wptr;   // the mapped compute queue, read from its HQD
    u32 fault_status, fault_addr_lo;
    u32 kiq_doorbell_ctl, kiq_pq_control, kiq_pq_base, kiq_pq_status, cp_stat, kiq_rptr_late, ring_dw0, ring_dw1;   // diagnostics of the KIQ after the doorbell
    int ok;
};

struct rn_cp_start {
    u32 pfp_lo, pfp_hi, me_lo, me_hi, mec_lo, mec_hi;
};

struct rn_gfx_result {
    u32 step;                                 // 0 = not started, higher = how far it got
    u32 me_cntl_before, cp_stat_before;       // CP_ME_CNTL and CP_STAT before the CP is touched
    u32 me_cntl, cp_stat, rptr, wptr, scratch;
    u32 rptr_shadow, ring0;                   // memory read back after the test
    u32 trace[8][3];                          // CP_ME_CNTL, CP_STAT, CP_RB0_RPTR at 0, 1, 2, 5, 10, 20, 50, 100 ms after the wptr write
    u32 fault_status, fault_addr_lo, fault_addr_hi;   // GCVM_L2_PROTECTION_FAULT_*, after the test
    u32 me_cntl_imm, me_cntl_10ms;            // CP_ME_CNTL right after the unhalt write, and 10 ms later
    u32 rb0_cntl_rd, rb0_base_rd, rb0_base_hi_rd, rb_active_rd, max_ctx_rd, device_id_rd, pfp_pc_rd, me_pc_rd;   // read back of what was written
    int ok;
    // Navi 33 boot diagnostics. A verified entry is a low/high pair on one pipe.
    u32 halted_me, halted_mec, verified_entries, mec_running, pre_submit_stat;
    const char *init_error;
};

struct rn_compute_result {
    u32 step;
    u32 scratch, active_rd, pq_control_rd, mqd_base_rd, rptr, wptr, rptr_shadow, ring0;
    u32 trace[8][3];                          // CP_MEC_RS64_CNTL, CP_HQD_ACTIVE, CP_HQD_PQ_RPTR at 0, 1, 2, 5, 10, 20, 50, 100 ms after the wptr write
    u32 fault_status, fault_addr_lo, fault_addr_hi;
    int ok;
};

struct rn_dispatch_result {
    u32 step;
    u32 fence, fence_before, rptr, wptr, active, scratch;
    u32 target, target_before;                // the dword the shader stores to (0 if no store was asked for)
    u32 trace[6][2];                          // CP_HQD_PQ_RPTR and the fence at 0, 1, 5, 20, 100, 500 ms after the wptr write
    u32 fault_status, fault_addr_lo, fault_addr_hi;
    int ok;
};

struct rn_ih_result {
    u32 step;
    u32 rb_cntl_rd, wptr_reg, wptr_shadow, rptr_reg, base_rd, cp_int_rd;
    u32 entry[16];                            // the first two interrupt vectors of the ring (8 dwords each)
};

#ifdef __cplusplus
extern "C" {
#endif

// Programs the GC memory hub: system aperture on the VRAM range, VMID 0 enabled with its page table, L1 TLB and L2 cache.
void rn_gfxhub_enable(struct rn_device *adev, const struct rn_gmc *gmc);
void rn_mmhub_enable(struct rn_device *adev, const struct rn_gmc *gmc);   // mmhub_v3_0_gart_enable: the same GART window and page table on the second memory hub (Linux does both)
void rn_mmhub_enable_user_contexts(struct rn_device *adev, u64 startVa, u64 endVa, u32 depth, u32 firstVmid, u32 lastVmid);
void rn_mmhub_state(struct rn_device *adev, u32 out[8]);
void rn_mmhub_fault_state(struct rn_device *adev, u32 out[3]);   // status, addr_lo, addr_hi

// The VMID 0 page table (VRAM, at gmc.pt_vram_offset) maps the GART window gmc.gart_start..gart_end in 4 KB pages. rn_gfxhub_enable
// zeroes it; rn_gart_map_page then makes page `page` of the window point at a system memory page (bus address as the IOMMU or the
// physical address gives it: valid, system, snooped, readable, writeable). Do this before rn_gfxhub_enable, which also flushes the TLBs.
u64 rn_vram_pte(u64 vram_offset);   // the PTE of a page of local VRAM at that offset in VRAM (what the user address spaces map VRAM buffers with)
u64 rn_system_pte_nc(u64 bus_addr);   // the same with MTYPE_NC, for program data in system memory (userptr buffers)
u64 rn_system_pte(u64 bus_addr);   // the PTE of a page of system memory: VALID, SYSTEM, SNOOPED, readable, writeable, executable, MTYPE_UC (what the GART and the user address spaces map host memory with)
void rn_gart_map_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page, u64 bus_addr);
void rn_gart_unmap_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page);   // an invalid PTE; follow with rn_gart_flush
void rn_gart_clear(struct rn_device *adev, const struct rn_gmc *gmc);
void rn_gart_map_vram_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page, u64 mc_addr);   // a GART page that points at VRAM
// With the hub already on: change or remove a PTE (bus 0 = unmap), then flush VMID 0's TLBs through invalidation engine 17, the one
// Linux reserves for the GART (gmc_v11_0_flush_vm_hub). Returns 0 once the engine acknowledges, -1 on timeout.
int rn_gart_update_page(struct rn_device *adev, const struct rn_gmc *gmc, u32 page, u64 bus_addr);
int rn_gart_flush(struct rn_device *adev);
int rn_mmhub_gart_flush(struct rn_device *adev);
int rn_navi33_gart_flush_hubs(struct rn_device *adev, int flushMmhub);
int rn_navi33_vm_invalidate_fast_hubs(struct rn_device *adev, u32 vmid, int flushMmhub);
int rn_navi33_vm_invalidate_fast(struct rn_device *adev, u32 vmid);
int rn_vm_bind_hubs(struct rn_device *adev, u32 vmid, u64 tableVramOffset, int bindMmhub, int useMesInv);

enum {
    RN_NAVI33_IRQ_OK = 0,
    RN_NAVI33_IRQ_BAD_RING = 2,
};

struct rn_navi33_irq_result {
    u32 error;
    u32 ih_rb_cntl, ih_base_lo, ih_base_hi, ih_wptr, ih_rptr, me_int_cntl;
    u32 processed, overflow, entries;
    u32 last_client, last_src, last_ring_id, last_data0;
    u32 first_words[8];
    u32 cli_dcn, cli_gfx, cli_vcn, cli_vmc, cli_cp, cli_other;
    u32 eop_entries, vcn_trap_entries, sdma_trap_entries;
    u32 dcn_vupdate_entries, dcn_vstartup_entries, dcn_pflip_entries, dcn_hpd_entries, other_entries;
    u32 dcn_pipe_vupdate_entries[4], dcn_pipe_vstartup_entries[4], dcn_pipe_pflip_entries[4];
    u32 dcn_hpd_mask, dcn_vupdate_pipe_mask, dcn_vstartup_pipe_mask, dcn_pflip_pipe_mask;
};

int rn_navi33_irq_owner_enable(struct rn_device *adev, u64 ringVa, u32 ringBytes, u64 wptrShadowVa, int rearm,
                               struct rn_navi33_irq_result *out);
u32 rn_navi33_irq_drain(struct rn_device *adev, const volatile u32 *ring, const volatile u32 *wptrShadow,
                        u32 ringBytes, struct rn_navi33_irq_result *state);

struct rn_navi33_sdma_queue {
    volatile u32 *workspace_cpu;
    u64 workspace_gpu_va;
    u32 workspace_bytes;
    u32 wptr_dwords;
    u32 fence_seq;
    int active;
};

struct rn_navi33_sdma_result {
    u32 step;
    u32 s2a_before, s2a_after;
    u32 add_ok, add_status;
    u32 fence_expected, fence_observed;
    u32 fault_status;
    int ok;
};

int rn_navi33_sdma_queue_map(struct rn_device *adev, struct rn_navi33_sdma_queue *q,
                             struct rn_navi33_sdma_result *res);
void rn_navi33_sdma_queue_unmap(struct rn_device *adev, struct rn_navi33_sdma_queue *q);
int rn_navi33_sdma_fill_vram(struct rn_device *adev, struct rn_navi33_sdma_queue *q,
                             u64 vram_offset, u32 value, u64 bytes, int interrupt);
int rn_navi33_sdma_submit_ib(struct rn_device *adev, struct rn_navi33_sdma_queue *q,
                             u64 ib_va, u32 ib_dwords, u64 fence_va, u32 fence_value,
                             u32 vmid, int interrupt);
int rn_navi33_cp_dma_fill_vram(struct rn_device *adev, u64 vram_offset, u32 value, u64 bytes,
                               u64 scratch_ib_va, volatile u32 *scratch_ib_cpu, u32 scratch_ib_bytes,
                               u64 fence_va, volatile u32 *fence_cpu, u32 *fence_seq);
void rn_compute_state_addresses(struct rn_device *adev, u32 out[6]);

// Runs a packet list on SDMA0's gfx ring (the setup of rn_sdma0_test, reprogrammed) and waits for the read pointer to reach its end.
// Addresses inside the packets are whatever the SDMA can translate: MC addresses in the VRAM aperture, or GART addresses.
void rn_sdma0_run(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, const u32 *pkt, u32 dwords,
                  struct rn_sdma_run_result *res);

// Starts SDMA0 on a ring of ring_bytes at ring_vram_offset (the read and write pointer shadows follow in the same page) and
// asks it to write a magic value to target_vram_offset. Everything lives in VRAM, so no GART mapping is needed.
// va_base is added to the offsets to form the addresses the SDMA uses: RN_VRAM_MC_BASE (system aperture) or 0 (the identity GART window).
void rn_sdma0_test(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, u64 target_vram_offset, struct rn_sdma_result *res);

// First command on the graphics ring (gfx_v11_0_config_gfx_rs64, gfx_v11_0_cp_gfx_resume and gfx_v11_0_ring_test_ring): points the CP
// at its firmware entry, programs ring 0 of the gfx pipe 0 in VRAM (no doorbell, no MES) and asks it to write a magic value to
// SCRATCH_REG0 with SET_UCONFIG_REG. Needs rn_gfxhub_enable and the RLC booted. With init33, this also owns
// the constants and CP resume stages. Never call it again after boot or once MES has started.
void rn_gfx_ring_test(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, const struct rn_cp_start *pc,
                      struct rn_gfx_result *res, bool init33);

// First command on a compute queue: the MEC pipes are activated and one hardware queue (MEC 1, pipe 0, queue 2) is programmed straight
// into the CP_HQD_* registers the way gfx_v11_0_kiq_init_register does for the KIQ, then SET_UCONFIG_REG writes SCRATCH_REG0.
// Needs rn_gfx_ring_test to have run first (it points the MEC at its firmware). Written from the Linux sources.
void rn_compute_ring_test(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, struct rn_compute_result *res);

// First shader dispatch: on the compute queue that rn_compute_ring_test left active, a shader that is a single s_endpgm is set up
// (SET_SH_REG: program address, resources, thread counts) and run as one workgroup of one thread (DISPATCH_DIRECT), followed by a
// RELEASE_MEM that writes 0xF00DF00D to a fence in VRAM when the dispatch is done. Written from nvd.h and the register headers, and
// from the packet layout of gfx_v11_0_ring_emit_fence; NOT yet run on hardware.
// With target_vram_offset nonzero the shader is not just s_endpgm: it stores 0x600DC0DE to that VRAM dword (global_store_b32, the
// instruction words hand-assembled from the encodings in LLVM's MC tests, llvm/test/MC/AMDGPU/gfx11_asm_*.s).
void rn_compute_dispatch_test(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u64 shader_vram_offset, u64 fence_vram_offset,
                              u64 target_vram_offset, u64 target_gpu_va, volatile u32 *host_target, u32 int_sel,
                              int (*wait_done)(void *ctx, u32 timeout_ms), void *wait_ctx, struct rn_dispatch_result *res);
// (With wait_done set, the fence is not polled: after the submission the caller's function waits, e.g. for the interrupt, and the fence
// is read once afterwards.)
// (With target_gpu_va and host_target set, the shader stores to that GPU address instead - a GART-mapped host page - and the result is
// read from host_target; target_vram_offset is then ignored.)

// Interrupt handler (ih_v6_0_irq_init, simplified): ring 0 of OSSSYS in VRAM, its write pointer written back to memory, no MSI and no
// doorbell; the CP's end-of-pipe timestamp interrupt for MEC pipe 0 is enabled. A RELEASE_MEM with int_sel 2 then makes the CP
// push an interrupt vector into the ring, which rn_ih_read shows. Written from the Linux sources; NOT yet run on hardware.
// Doorbells: the NBIO doorbell aperture is switched on, and while rn_set_doorbell has a base, the compute queue is programmed with a
// doorbell (CP_HQD_PQ_DOORBELL_CONTROL, wptr polling off) and every submission is a 64-bit write of the wptr to that doorbell instead of a
// register write. base is the mapped doorbell BAR (BAR2), dword_index the queue's doorbell in dwords (mec_ring0 << 1 = 6 here).
// before[0..2] receive DOORBELL_APER_EN, S2A_DOORBELL_ENTRY_0_CTRL and _3_CTRL as they were; APER_EN is only written if it was 0, and the
// two S2A entries (nbio_v4_3_gc_doorbell_init) only if write_s2a is set.
void rn_doorbell_aperture_enable(struct rn_device *adev, int write_s2a, u32 before[3]);
void rn_set_doorbell(volatile void *base, u32 dword_index);

// msi: IH_RB_CNTL.RPTR_REARM, the ring re-arms the message-signalled interrupt when the read pointer is written.
// Command submission on the compute queue that rn_compute_ring_test programmed (through its doorbell if one is set): appends an
// INDIRECT_BUFFER packet for the command buffer at ib_va (ib_dwords PM4 dwords) and a RELEASE_MEM that writes fence_value to fence_va
// (a GPU address, VRAM aperture or GART) when the buffer has executed. The ring is addressed by the running wptr counter, so it wraps.
int rn_compute_lock_init(void);   // allocates the lock rn_compute_submit_ib takes; call before the first submit
void rn_compute_lock_free(void);
// ts_va (0: none) is a 16-byte slot, 8-byte aligned, that gets the 64-bit GPU clock counter (RN_GPU_TICK_NS per tick) twice: at +0 when the work queued before this job has left
// the pipeline and at +8 when this job has, before its fence is written.
#define RN_GPU_TICK_NS 10                    // the 100 MHz reference clock of RDNA3 (unverified against wall time until the AppUsage figures are read on the card)
int rn_compute_submit_ib(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, u64 ib_va, u32 ib_dwords,
                         u64 fence_va, u32 fence_value, u32 vmid, u64 ts_va = 0);   // vmid: the VM the IB's addresses are translated in (0: the GART window, 1 to 7: a user VM)
// The user VMIDs 1 to 7 (the MES owns 8 to 15): a page table in VRAM each, `depth` directory levels (0: flat) over [start_va, end_va].
void rn_vm_enable_contexts(struct rn_device *adev, u64 start_va, u64 end_va, u32 depth, u32 first_vmid, u32 last_vmid);   // depth: directory levels above the page table (Linux: 3 over 48 bits)
int rn_vm_bind(struct rn_device *adev, u32 vmid, u64 table_vram_offset);   // 0 unbinds; flushes the VMID's TLBs
void rn_vm_write_pte(struct rn_device *adev, u64 table_vram_offset, u32 index, u64 pte);
int rn_vm_flush(struct rn_device *adev, u32 vmid);
u64 rn_gart_read_pte(struct rn_device *adev, const struct rn_gmc *gmc, u32 page);
void rn_vm_clear_fault(struct rn_device *adev);
void rn_vm_flush_stats(u32 out[2]);   // [0] TLB flushes whose acknowledge never came, [1] the last acknowledge register value read
// Fills ib with the PM4 of a 1x1x1 dispatch of the shader at shader_va (the packets of rn_compute_dispatch_test, without the fence)
// and returns the number of dwords.
// What the compute queue and the memory hub say now: HQD read pointer, wptr, active, CP_STAT, the VM fault status and address.
void rn_compute_diag(struct rn_device *adev, u32 out[11]);   // out[8..10]: SDMA0_VERSION (0x600 when the GC is powered), GRBM_STATUS, RLC_GPM_STAT
// RLC safe mode (gfx_v11_0_set_safe_mode): keeps the graphics block out of GFXOFF while it is being used; enter 0 leaves it again.
// The doorbell and queue registers as they are now (compare with the values that were programmed): HQD doorbell control, CP_PQ_STATUS, the
// MEC doorbell range (lower, upper), NBIO DOORBELL_APER_EN, HQD PQ base, PQ control, MQD base.
// The kernel graphics queue (ME 0, pipe 0, queue 0), mapped through the MES like the compute queue (ADD_QUEUE with MES_QUEUE_TYPE_GFX and map_legacy_kq), and a self test on it:
// a SET_UCONFIG_REG to SCRATCH_REG0, a WRITE_DATA to memory and a RELEASE_MEM fence. Needs rn_mes_start to have mapped the compute queue (it reuses the scheduler ring).
struct rn_gfxq_result {
    u32 step;                                                  // 1 doorbell range set, 2 MQD written, 3 ADD_QUEUE answered, 4 queue active, 5 scratch test, 6 WRITE_DATA, 7 RELEASE_MEM
    u32 add_status, add_ok;                                    // api status of the ADD_QUEUE frame, and whether the scheduler answered it
    u32 hqd_active_before, hqd_active, hqd_cntl, hqd_base, mqd_base, doorbell_ctl, rptr, wptr;   // CP_GFX_HQD_* before the map and after it
    u32 cp_stat, me_cntl, scratch, write_data, fence, rptr_word, fault_status, fault_lo, fault_hi, csb_dwords;
};
void rn_gfx_queue_map(struct rn_device *adev, struct rn_gfxq_result *res, bool init33);
void rn_gfx_ring_pointers(struct rn_device *adev, u32 *rptr, u32 *wptr);   // the graphics ring's read pointer word (in memory) and the write counter
void rn_gfx_clock_gating(struct rn_device *adev, u32 out[4]);
struct rn_navi33_gfx_cg_result {
    u32 flags, applied, verified, sdma_instances;
    u32 safe_mode_acked;
    u32 mgcg_before, mgcg_after;
    u32 cgcg_before, cgcg_after;
    u32 wptr_poll_before, wptr_poll_after;
    u32 cp_int_before, cp_int_after;
    u32 ring0_before, ring0_after;
    u32 ring1_before, ring1_after;
    u32 sdma0_before, sdma0_after;
    u32 sdma1_before, sdma1_after;
    u32 gpm_thread_before, gpm_thread_after;
    u32 grbm_status_before;
    u32 grbm_status, rlc_gpm_stat;
};
void rn_navi33_gfx_clock_gating(struct rn_device *adev, u32 flags, u32 sdma_instances, struct rn_navi33_gfx_cg_result *res);   // GC clock gating and GUI idle interrupts; out: CGTT override, CGCG/CGLS, CP_INT_CNTL, CP_INT_CNTL_RING0
int rn_gfx_queue_reset(struct rn_device *adev, u32 info[4]);   // see gfx11.cpp; info as for rn_compute_queue_reset
// An indirect buffer on the graphics queue followed by a fence write (the same two packets rn_compute_submit_ib sends); 0, -EAGAIN when the ring stayed full for 2 s without the
// read position moving (nothing was written), -EINVAL.
// One IB of a job: its address inside a mapping of the connection and its length. All the IBs of a job go into the ring as one frame.
struct rn_gfx_ib { u64 va; u32 dwords; };
int rn_gfx_submit_chain(struct rn_device *adev, const struct rn_gfx_ib *ibs, u32 count, u64 fence_va, u32 fence_value, u32 vmid, u64 ts_va = 0);
int rn_compute_queue_reset(struct rn_device *adev, u32 info[4]);   // see gfx11.cpp; info: [0] failed step, [1] HQD_ACTIVE after the dequeue, [2] api status of the failing frame, [3] HQD_ACTIVE after the re-map
void rn_compute_ring_state(struct rn_device *adev, u32 out[4]);   // [0] rptr write-back word, [1] wptr word, [2] driver wptr of the mapped compute ring, all in dwords, [3] submits that had to wait for room
void rn_compute_diag2(struct rn_device *adev, u32 out[8]);
void rn_mes_state(struct rn_device *adev, u32 out[15]);
void rn_gfx_constants_init(struct rn_device *adev);   // gfx_v11_0_hw_init steps between the memory hub and the CP resume (golden TCP_CNTL, read timeout, SH_MEM per VMID, doorbell ranges)
extern u64 gMesHostLogBase;       // the MES working area in host memory (the default; rednavi_mes_host=0 for VRAM): logical offset of the host buffer (GART address minus the VRAM MC base), its CPU mapping and size
extern volatile u8 *gMesHostMem;
extern u64 gMesHostSize;
void rn_hdp_flush(struct rn_device *adev);   // soc21_flush_hdp: write 0 to HDP_MEM_COHERENCY_FLUSH_CNTL and read it back
void rn_mec_enable(struct rn_device *adev);   // MEC pipes out of reset and running, no queue
void rn_mes_doorbell_regs(struct rn_device *adev, u32 out[12]);   // CP_MES_DOORBELL_CONTROL1..6 per MES pipe
void rn_scan_hqds(struct rn_device *adev, u32 out[33]);   // the active ME 1 queues: 8 x {pipe*8+queue, doorbell control, rptr, wptr}, count

struct rn_mes_result {
    u32 step;
    u32 cntl, p0_pc, p0_pc10, p1_pc, p1_pc10;     // CP_MES_CNTL and the instruction pointers of both pipes (the second 10 ms after the first)
    u32 kiq_active, kiq_doorbell_ctl, kiq_rptr;   // the MES KIQ queue (ME 3, pipe 1)
    u32 sched_active;                              // the scheduler queue (ME 3, pipe 0) loaded through MAP_QUEUES
    u32 ring_fence, api_status;                    // QUERY_SCHEDULER_STATUS fence and the last frame's completion word
    int hw_res_ok, add_ok;
    u32 hw_res1_status;
    u32 init_state[10];                            // at the start of rn_mes_start: CP_MES_CNTL, RLC_CP_SCHEDULERS, pc pipe 0/1, HQD ACTIVE me3 pipe 0/1, doorbell control me3 pipe 0/1, MEC active queue mask, bootload status
    u32 fault_addr[2];                             // GCVM_L2_PROTECTION_FAULT_ADDR_LO32/HI32 (4 KB page number) at the end of the MES bring-up
    u32 ring_head[8];                              // when SET_HW_RESOURCES got no answer: scheduler ring dwords 0..3, rptr word, wptr word, ring fence, api status
    u32 sched_hqd[10];                             // the scheduler's HQD after the KIQ mapped it: PQ_BASE lo/hi, MQD_BASE, PQ_CONTROL, DOORBELL_CONTROL, RPTR, WPTR_LO, ACTIVE, RPTR_REPORT_ADDR, WPTR_POLL_ADDR
    u32 ktest[6];                                  // KIQ ring test (WRITE_DATA to SCRATCH_REG0, 0xDEADBEEF expected) and the KIQ pc after it: after the scheduler queue map, after SET_RESOURCES, after the stuck map
    u32 hqd_active;                                // MEC queues with CP_HQD_ACTIVE set before the legacy map, bit pipe * 8 + queue
    u32 cp_me_cntl, mec_cntl, rlc_sched;           // CP_ME_CNTL, CP_MEC_RS64_CNTL, RLC_CP_SCHEDULERS before the MES start
    u32 bootload, rlc_srm, cp_stat0;               // RLC_RLCS_BOOTLOAD_STATUS, RLC_SRM_CNTL and CP_STAT before the MES start
    u32 fw_ver0, fw_ver1;                         // CP_MES_GP3_LO of each pipe right after the start: the version of the image that runs
    int sched_cfg_ok;
    u32 q_pipe, q_queue;                          // the hardware queue the MES gave ours
    u32 q_active, q_doorbell_ctl, fault_status;    // the legacy compute queue mapped by ADD_QUEUE
    u32 sched_version, kiq_version, sched_rptr, sched_wptr, mepc, mcause, ring_fence_late, p0_pc_end;   // diagnostics after the last stage
};
// Bring up the MES in stages (docs/COMPAT.md): start[] = {pipe0 start lo, hi, pipe1 start lo, hi} from the firmware headers. Needs the doorbell
// aperture mapped (rn_doorbell_aperture_enable and rn_set_doorbell). base is a VRAM offset with 0x40000 bytes free (0x54000 when the log
// buffer is in VRAM: gMesDbgExt with no host buffer, rednavi_mes_dbgext=2; with the host buffer of rednavi_mes_dbgext=1 the area is unused).
void rn_mes_start(struct rn_device *adev, u64 va_base, u64 base, const struct rn_gmc *gmc, const u32 start[4], u32 max_step, void (*progress)(void *ctx, u32 step),
                  void *ctx, struct rn_mes_result *res);   // read-only: MES control and the state of its two pipes
void rn_gc_safe_mode(struct rn_device *adev, int enter);
u32 rn_build_dispatch_ib(struct rn_device *adev, u32 *ib, u64 shader_va);

// The way Linux runs compute queues (gfx_v11_0_kiq_* and gfx11_kiq_map_queues): the KIQ, a queue the firmware knows (ME 1, pipe 3,
// queue 0, announced to the RLC with RLC_CP_SCHEDULERS), is programmed through the CP_HQD_* registers; the compute queue is then handed to
// the firmware with SET_RESOURCES and MAP_QUEUES from a complete MQD in memory (ME 1, pipe 0, queue 3, doorbell slot mec_ring0 + 1 =
// dword 8). Afterwards rn_compute_submit_ib and rn_compute_diag work on that mapped queue. Needs a doorbell (rn_set_doorbell).
// kiq_off and queue_off are VRAM offsets of two 24 KB areas (ring, MQD at +0x2000, EOP at +0x4000).
// max_step stops early, to find a step that hangs the machine: 1 RLC_CP_SCHEDULERS, 2 + program the KIQ registers, 3 + the compute queue's
// MQD, 4 + SET_RESOURCES/MAP_QUEUES and the KIQ doorbell. progress (if set) receives the step about to run, before it runs.
void rn_kiq_map_compute(struct rn_device *adev, u64 va_base, u64 kiq_off, u64 queue_off, u32 max_step, void (*progress)(void *ctx, u32 step),
                        void *progress_ctx, bool rlc_sched, u32 kiq_pipe, u32 kiq_queue, struct rn_kiq_result *res);

void rn_ih_enable(struct rn_device *adev, u64 va_base, u64 ring_vram_offset, u32 ring_bytes, u64 wptr_shadow_vram_offset, int msi);
// Acknowledge: the read pointer is set to the current write pointer (which re-arms the next MSI). Returns the write pointer.
u32 rn_ih_ack(struct rn_device *adev, u32 ring_bytes);
void rn_ih_read(struct rn_device *adev, u64 ring_vram_offset, u64 wptr_shadow_vram_offset, struct rn_ih_result *res);

#ifdef __cplusplus
}
#endif

#endif
