# RedNavi: notes for coding agents and contributors

Native macOS display driver for the AMD Radeon RX 7800 XT (Navi 32, RDNA 3, PCI `1002:747E`). Read `README.md` for the state, then `docs/ARCHITECTURE.md`, `docs/ROADMAP.md`, `docs/TEST_MACHINES.md` and the bring-up notes in `docs/`. For several monitors at once, start from `docs/MULTIMONITOR.md`.

## Layout

- `RedNavi/`: the probe kext (`kern_probe.cpp`, matches the GPU; the stages that write to the card run by default only on a `write_ok` board in a build with all the firmware headers; the defaults are `RedNavi/rn_boot_args.h`, every boot-arg is in `docs/BOOT_ARGS.md`, and new stages start as opt-in), `smu13.cpp`, the generated `dcn_reglist.h` and `dcn_replay.h`.
- `RedNaviFB/`: the `IOFramebuffer` kext. It is separate because IOGraphicsFamily is in the system kernel collection, which OpenCore cannot link against; see `docs/INSTALL.md` for installing it.
- `mesa-bridge/`: Mesa's `ac_drm_*` layer over the kext's user client, the RADV patch set and the Vulkan test programs (`mesa-bridge/README.md`, `docs/M5_MESA_BUILD.md`). `RedNavi/rn_uapi.h` is the kext's user interface and must stay in step with the bridge's copy.
- `compat/`: LinuxKPI-style compatibility layer (`docs/COMPAT.md`). `tests/host/`: host tests, run with `make test`.
- `tools/`: Python helpers (IP discovery decoder, VBIOS and EDID parsers, firmware header generators, Linux register-dump scripts).
- `docs/logs/`: raw dumps from real runs, with vendor firmware and monitor serial numbers left out.

## Build

```
sh scripts/bootstrap.sh     # fetches MacKernelSDK
make DEBUG=1                # or: make
make test                   # host tests: compiles no kext
```

`make` builds `RedNavi.kext` and `RedNaviFB.kext` under `build/<Config>/`. Firmware headers (`RedNavi/psp_*.h`, `RedNavi/dmub_*.h`) are generated locally from linux-firmware with `tools/gen_*_fw_header.py` and are git-ignored; without them the corresponding stages are compiled out.

## How to work

`docs/CODING_RULES.md` has the rules for the code. These are the ones for the work:

- **Issues and the GitHub Project come first.** Before starting any task:
  - Check for an existing issue; create one if none exists.
  - If it is unassigned or assigned to you, set its status in the GitHub Project.
  - If it is assigned to someone else, leave it alone. If it has been stale for a while, or you want to help, ask the user to ping the assignee(s) on Discord first.
  - Keep the Project status current as you work, and never leave it behind.
  Why: the Project is the one place that shows who is on what, and a silent overlap wastes work.
- **Work is batched by risk.** What the host can prove (pure logic, headers, warnings, refactors with identical code) is done in one pass and proven with `make test` and a Debug and a Release build, with the firmware headers where the change touches those stages.
  Why: a round trip per step costs more than the step.
- **A refactor is safe when the generated code is the same, not when it compiles.** Everything else that touches locks, teardown, MMIO or timeouts is a hardware change.
  Why: a conversion that holds a lock for longer builds without a warning.
- **One reboot tests one milestone: many small changes, at most one that could stop the boot, and that one behind a boot-arg where possible.** Every commit boots on its own.
  Why: five risky changes and one hang cost more reboots than they saved.
- **A healthy boot proves only what it ran.** Timeouts, teardown and error paths are proven on the host or called unverified.
  Why: they do not run until the day they are needed.
- **An agreed batch runs to its end.** It stops for a hardware ambiguity, a design conflict, a change to `rn_uapi.h`, a failure nobody can explain, or work that outgrows what was agreed. Pushing, installing and rebooting are agreed separately.
  Why: a question that the code can answer wastes a person, and a guess about hardware wastes a boot.
- **The fastest tool that can prove it.** Python for masks, offsets and dumps, with every result cut to 32 bits; the compiler for layouts, templates and generated code.
  Why: Python integers do not wrap, and only the compiler knows the padding.
- **Files split where state splits.**
  Why: moving code without its state spreads the coupling over more files.

## Conventions

- Code, comments, docs and commit messages are in English, in plain prose.
- Licence is GPL-3.0-only (`LICENSE`). Files with outside contributions from the BSD-3-Clause period keep `SPDX-License-Identifier: BSD-3-Clause` and their copyright line; they are listed in `NOTICE`, never relicense them. New files of our own start with `SPDX-License-Identifier: GPL-3.0-only`. Do not copy code from projects with incompatible or restrictive licences (NullMoth's kexts and plugin are PolyForm Noncommercial; also do not copy from NootedRed or LegacyRed). Write from scratch; FreeBSD's drm-kmod and the Linux amdgpu driver are references for ideas and register definitions.
- Do not commit vendor firmware (linux-firmware's LICENSE.amdgpu allows binary redistribution only and forbids reverse engineering and disassembly; do not disassemble it either), headers generated from it, the VBIOS image or raw EDIDs (they carry serial numbers). The probe publishes them as ioreg properties; cut them out of logs before committing.
- Say what is verified on hardware and what is not. Mark anything read from the Linux sources but never run as unverified.

## Hard-won facts

- The GC memory hub registers (`GCMC_VM_*`, `GCVM_*`) have different offsets in GC 11.0.3 (`gfxhub_v3_0_3`) than in 11.0.0; `RedNavi/gc_regs.h` is generated from the 11.0.3 headers. Check which `gc_11_0_x` header a Linux file includes before copying register numbers.
- GC and SDMA registers read 0 while the GC is in GFXOFF (also on Linux, unless `amdgpu_gfxoff` is written 0). A read of 0 from a block that must have a nonzero ID register means "powered down" or "wrong offset", not "works".
- The compat layer's `gpu.reg_offset` bases are only valid after the IP discovery table is parsed; set them just before use.

- VRAM is written through one index/data register pair (`MM_INDEX`, `MM_INDEX_HI`, `MM_DATA`) that every thread shares: always go through `rn_vram_rd32`/`rn_vram_wr32`, which hold `gpu.mmio_idx_lock`. A mode change (DMCUB mailbox) and a program's page tables met 194 times in about 12,000 accesses over ten mode changes under load on the RX 7800 XT; without the lock each of those can put a value at the wrong address.
- OpenCore refuses to inject a kext whose `OSBundleLibraries` is incomplete or names a library outside the boot kernel collection. The only trace is `Prelinked injection ... - Invalid Parameter` in the OpenCore log.
- Every engine must be started, also one the driver does not use: SDMA1 left halted since reset kept the RLC from ever seeing the GC idle, so the SMU read 100 % activity and held the top clock (97 W of board power at an idle desktop, 63 W with it running). Halting it again after it has run does not bring the fault back, so an A/B test in one boot misleads.
- `IOLog` output may not show up in `log show`; read the properties on the `RedNaviProbe` node (`ioreg -rn RedNaviProbe -l -x`).
- Reading all registers of the DCN list (`tools/dcn32_reglist.txt`) hangs the machine (clock- or power-gated blocks). Read only registers of live blocks.
- `IODisplay::readFramebufferEDID` calls `getAttributeForConnection` with a NULL value pointer.
- The verbose boot console lags the kernel: the last visible line can be stale.
- After a hang with no SSH, the only record is NVRAM: `nvram rednavi-trace-prev rednavi-trace-accel-prev rednavi-trace-dmcub-prev rednavi-trace-modeset-prev`, read after the first boot that follows, before any second reboot (it overwrites them). See `docs/TEST_MACHINES.md`.
- A kext with an unresolved symbol of its own (a global whose definition was deleted, only an `extern` left) builds and links, and then fails when it is linked into the kernel collection at boot: frozen test screen, no SSH, recovery needs the emergency stick. The Makefile fails the build on any unresolved `_g[A-Z]` symbol; run `nm -u` on the binary after removing code. The kernel stack is 16 KB and cannot be widened: big local structs in `sdmaTest` are `static`.
- GART pages of system memory need the Linux PTE: `VALID | SYSTEM | SNOOPED | EXECUTABLE | READABLE | WRITEABLE | MTYPE_UC << 48` (`MTYPE_UC` is 3, `navi10_enum.h`). Without the MTYPE the MES scheduler read its ring from host memory but never wrote its answers back.
- The MES log area is 0x4000 bytes of log plus 0x40000 of scratch (0x44000; read it off the size of `debugfs amdgpu_mes_event_log`). A smaller area is overrun by the firmware, in host memory with a GCVM fault one page past the buffer, in VRAM over whatever follows (it was the GART page table).
- The MES KIQ ring is filled with the NOP `0xFFFF1000` and each commit is padded to 256 dwords with it (`gfx_v11_0_ring_funcs_kiq`); a zero dword in the PM4 stream parks the KIQ pipe at 0x51ad and the scheduler's `MAP_QUEUES` is dropped. The healthy idle value is 0x518c (Linux, 3000 of 3000 samples).
- A register that Linux reads without consequence can matter here: the MES firmware uses `GRBM_GFX_CNTL` itself, so poll loops that select ME/pipe while it runs are a suspect. Debug a hang by reading properties on a boot you can reach, not by looping reboots; and a result that depends on the boot is a layout problem until proven otherwise.
- DisplayPort: the DMCUB the firmware (GOP) leaves running never consumes the transmitter ENABLE of PHY 0 (the second DisplayPort connector of the 7800 XT) and stays stopped until a reboot; INIT and DISABLE before it do not help. With the driver's DMCUB loaded in HDMI mode (`rednavi_dmub_load=1 rednavi_dmub_psp=1`) the same command works. A stopped DMCUB also breaks the other connectors: read `dp-tx-fail` before blaming the port that failed last.
- Boot on DisplayPort: the firmware (GOP) lights the same pipe as on HDMI (OTG0, HUBP0, formatter); only `OTG0_PIXEL_RATE_CNTL`, `DP_DTO0_PHASE`, `DP_DTO0_MODULO`, `OTG0_PHYPLL_PIXEL_RATE_CNTL` (the PHY number on HDMI) and bit 12 of `OTG0_OTG_CONTROL` differ, so the driver inherits it without training. The HDMI stream encoder was never set up in such a boot: its registers must not be read before its symbol clock runs, and they are written from constants (`DIG_CLOCK_PATTERN` 0x1f; with 0x63 there was no signal). A stream FIFO error after the move gave a black picture once; another mode set cleared it.
- A DisplayPort mode set writes clock, timing generator and formatter registers an HDMI mode set never touches (`OTG_PIXEL_RATE_DIV`, `OTG0_OTG_H_TIMING_CNTL` and others of replay groups 1 to 4): leaving DisplayPort must put all of them back, or HDMI underflows (black picture at 144 Hz). After an HDMI mode set `DIG_FIFO_ERROR` reads 2 with the picture on screen; 1 was seen with a black one. Resetting the stream FIFO once more after the transmitter is on, outside a move, gave a black picture and an underflow.
- HDMI: the firmware (GOP) pairs stream and link encoder by PHY (HDMI-A-3 is phy 1, encoder 1, HPD2, DDC line 2; HDMI-A-4 is phy 3, encoder 3, HPD0, DDC line 0). Moving the link to the other connector while keeping the encoder (`rednavi_hdmi_switch=1`) gave no signal and the machine stopped answering. A read-only dump of display clock registers (0x52 to 0xa4 of DMU base 1) and of the whole 0x208b to 0x20b0 front-end range hung the boot: check each register is in a clocked block before reading it. Which one hung is not known. Moving the link works (both directions, 2026-11-29) in the order of a Linux trace: old pair apart, old PLL off, SET_PIXEL_CLOCK and PHYPLL resync, OTG on, new link and stream encoder, FIFO, transmitter, reconnect, then the whole mode programmed once more (without it, DIG_FIFO_ERROR and no signal). The transmitter command needs `digfe_sel` = 1 << encoder: with 0, as in the trace, a plain mode set gave no signal. `tools/linux_hotplug_trace.sh` records what Linux writes and sends while a cable moves; work from such a trace, not from guesses.

## Safety

The probe writes to a real GPU from the kernel and can hang the machine. Test on a system whose display does not depend on this card, keep SSH enabled, and keep a USB copy of the OpenCore EFI without the kexts.
