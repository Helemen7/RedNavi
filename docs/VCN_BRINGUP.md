# VCN 4.0 bring-up (hardware video decode)

The RX 7800 XT has one VCN 4.0.0 instance (hardware ID 12, register base index 1). The goal is hardware video decode for macOS: first the block itself, then Vulkan video decode in RADV, then a VideoToolbox decoder on top. This page covers the first step.

## Stage 1: firmware, power, ring test (verified on hardware, 2026-12-06)

Boot-arg `rednavi_vcn=N`, with the PSP and SMU stages already running (`rednavi_smu_enable=1`) and the doorbell BAR mapped (`rednavi_doorbell_test=1`). The firmware header `RedNavi/vcn_fw.h` is generated locally from linux-firmware's `amdgpu/vcn_4_0_0.bin`:

```
python3 tools/gen_vcn_fw_header.py vcn_4_0_0.bin RedNavi/vcn_fw.h
```

It is git-ignored like the other firmware headers; without it the stage is compiled out. The result is published in the `vcn-init` property of the `RedNaviProbe` node.

The sequence (Linux `vcn_v4_0.c`):

1. The firmware goes to the PSP (`LOAD_IP_FW`, `GFX_FW_TYPE_VCN` 13). The PSP answers with where it put it, inside the TMR.
2. The SMU powers the block up (`PowerUpVcn`, 0x2A). Before this every VCN register reads 0xFFFFFFFF.
3. Stack (128 KB), context (512 KB), the firmware's shared page and a 4 KB ring are placed in VRAM at offset 0x58000000.
4. The block is started in dynamic power gating (DPG) mode, the mode Linux uses on this card.
5. The unified ring is set up, with doorbell dword 0x312 (`AMDGPU_NAVI10_DOORBELL64_VCN0_1` 0x188 << 1, + 2) routed to the VCN through S2A doorbell entry 4.
6. Ring test: one `VCN_ENC_CMD_END`, padded with NOPs to 64 dwords, written through the doorbell. The read pointer must move.

The modes of `rednavi_vcn`:

| Value | Start | Result on the desktop |
|---|---|---|
| 1 | without DPG, registers written directly | the VCPU never reports in (`UVD_STATUS` stays 4) |
| 2 | DPG, registers written directly through `UVD_DPG_LMA` | ring does not move, with or without the doorbell |
| 3 | DPG, register writes collected in a table that the PSP applies (`LOAD_IP_FW`, `GFX_FW_TYPE_VCN0_RAM` 49) | **ring test passes**: read pointer 0 to 64 in 1 ms |

What decided it: with the firmware loaded by the PSP into the protected TMR, the host's writes to the cache window registers do not take effect. Linux uses the indirect table whenever the PSP loads the firmware (`indirect_sram`), leaving the firmware window and the stack window's base at 0 for the PSP to fill in. Modes 1 and 2 stay in the code as references, but only mode 3 is known to work.

In DPG mode `UVD_STATUS` reads 0xDEADBEEF while the block is gated; that is normal, not a fault. The block wakes on its doorbell, not on a write to `UVD_RB_WPTR`.

## Next

- Decode messages on the ring (session create, decode, destroy) from a user-space test, then RADV's `VK_KHR_video_decode_*` through the bridge.
- A VideoToolbox decoder plug-in on top of that.
- Interrupts: the ring test polls; decode fences will need the VCN's IH source.
