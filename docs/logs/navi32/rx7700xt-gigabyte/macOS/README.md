# macOS diagnostic probe results (issue #48)

Hardware: Gigabyte RX 7700 XT, PCI ID 1002:747e, subsystem 1458:2414.
macOS Tahoe 26.7.5 (25G450), MacPro7,1, OpenCore 1.0.8, no secondary GPU.
Base commit: `1b095b4`; no rednavi_* boot arguments in the diagnostic boots.

## Original probe and custom diagnostic builds

The unmodified upstream probe was compiled and injected via OpenCore, but
the boot appeared to stall and SSH failed. No confirmed kernel panic or
reliable trace of the exact stall is available. USB EFI recovery worked.

| Test | Result |
| --- | --- |
| 1 | PCI_ONLY_OK; matched at boot, 1002:747e |
| 2 | VRAM_12GB_OK; BAR5 1 MiB, raw VRAM 0x2ff0 = 12,272 MiB |
| 3A | IFWI_READY; BAR0 256 MiB, insufficient to map the discovery location directly |
| 3B | DISCOVERY_SIG_OK; indirect VRAM address selectors used |
| 3C | DISCOVERY_OK; 0x614 bytes at 0x2feff0000 |
| 4 | ASIC_OK; original ASIC lookup identifies RX 7700 XT, 12,288 MiB, write_ok=0 |
| 5 | ASIC_OK; PCIe capabilities and PSP/SMU status samples only |
| FIX-6 | UPSTREAM_READ_ONLY_OK; full patched kext boots, original asic dictionary published |

The original report exports for [3C](test3c/), [4](test4/), and [5](test5/)
are extracted from the tester's filtered ZIPs. All three compare successfully
with the existing Linux reference (51 blocks, versions and base addresses).
Tests 1/2 and the session/excerpts are normalized copies of terminal output,
not direct exports. Source excerpts under diagnostic-source/ are diagnostic
variants based on the upstream code, not standalone production builds.

PSP SOS alive and ring status were zero; SMU response was 1. No mailbox
commands were sent. PCIe route capability checks passed but requester enable
remained off and no AtomicOps transactions were tested. ROM was not read.
The local firmware headers were missing. GC/SDMA/DCN runtime access was skipped.

## Follow-up: FIX-6

A full RedNavi kext built from the same commit, with a specific subsystem
guard for 1002:747e / 1458:2414, booted successfully on the tester's machine.
It bypasses early probe-time BAR reads, PCI memory-enable changes, global
initialization, AtomicOps enable and ROM decode for that hardware. Discovery
is read via MM_INDEX/MM_INDEX_HI selector writes with bounded validation;
the original publishAsic() publishes the asic dictionary, showing the proper
12 GB RX 7700 XT model and write-stages starting with no. No firmware or
engine initialization, framebuffer takeover or acceleration was attempted.

- [Reported FIX-6 collection output](fix6/terminal-output.txt) is a normalized
  transcript, **not** the original IORegistry export or report ZIP.
- [Reference source patch](fix6/rednavi-fix6.patch) is regenerated deterministically
  using the same build script against the verified upstream source at 1b095b4.
  It is included for review/reproduction, not applied by this PR.
- The reported comparison was SAME: 51 blocks. The actual FIX-6 discovery blob
  and original report ZIP remain on the tester's macOS machine and are not
  present here; no substitute blob has been generated.

The specific original hang cause is not isolated; several operations
were intentionally bypassed together. The board remains write_ok=0.
Further PSP/SMU bring-up should be separately gated and reviewed. No firmware,
EDID, full system IORegistry, or EFI/SMBIOS configuration is included.
