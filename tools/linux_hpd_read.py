#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7 and RedNavi contributors

"""Read the five HPDn_DC_HPD_INT_STATUS registers of an RX 7800 XT on Linux (root, amdgpu loaded, read-only), one register each.

    sudo python3 tools/linux_hpd_read.py

Plug the monitor into ONE connector, run this, note which HPD has bit 1 (DC_HPD_SENSE) set, move the cable and run it again.
It reads nothing else: no AUX and no DIG registers (reading the AUX registers of an HPD pin with no sink on it
turned the screen green on the desktop, 2026-11-28). Each line is flushed before the next register is read.
"""
import glob
import os
import struct
import sys

DMU_BASE2 = 0x34C0
HPD = {0: 0x1f14, 1: 0x1f1c, 2: 0x1f24, 3: 0x1f2c, 4: 0x1f34}   # offsets in the DMU segment 2, spacing seen in the Linux captures (HPD0 0x1f14 ... HPD4 0x1f34)


def find_card():
    for d in sorted(glob.glob("/sys/kernel/debug/dri/*")):
        try:
            if "amdgpu" in open(d + "/name").read() and os.path.exists(d + "/amdgpu_regs"):
                dev = open(d + "/device/device").read().strip() if os.path.exists(d + "/device/device") else ""
                if dev in ("", "0x747e"):
                    return d
        except OSError:
            pass
    raise SystemExit("no amdgpu debugfs for 1002:747e (amdgpu loaded? debugfs mounted? root?)")


def main():
    if len(sys.argv) != 1:
        sys.exit(__doc__)
    fd = os.open(find_card() + "/amdgpu_regs", os.O_RDONLY)
    for n in sorted(HPD):
        v, = struct.unpack("<I", os.pread(fd, 4, (DMU_BASE2 + HPD[n]) * 4))
        print(f"HPD{n}_DC_HPD_INT_STATUS 0x{HPD[n]:04x} 0x{v:08x}  sense={(v >> 1) & 1}", flush=True)


if __name__ == "__main__":
    main()
