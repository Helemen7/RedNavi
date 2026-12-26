#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Compare two pictures of tools/rt_ca_test.m (640x360 BGRA8), cell by cell.

usage: rt_ca_compare.py reference.raw picture.raw [tolerance] [picture.png]
"""
import struct
import sys
import zlib

W, H, CW, CH = 640, 360, 160, 120
NAMES = ["solid", "image", "text", "corners", "shadow", "mask", "group opacity", "IOSurface",
         "gradient", "rotation", "backdrop blur", "multiply"]


def png(path, data):
    rows = b"".join(b"\0" + b"".join(bytes((data[i + 2], data[i + 1], data[i])) for i in range(y * W * 4, (y + 1) * W * 4, 4))
                    for y in range(H))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def main():
    ref, got = (open(p, "rb").read() for p in sys.argv[1:3])
    tolerance = int(sys.argv[3]) if len(sys.argv) > 3 else 6
    assert len(ref) == len(got) == W * H * 4
    failed = 0
    for n, name in enumerate(NAMES):
        x0, y0 = n % 4 * CW, n // 4 * CH
        over = worst = 0
        for y in range(y0, y0 + CH):
            for i in range((y * W + x0) * 4, (y * W + x0 + CW) * 4, 4):
                d = max(abs(ref[i + k] - got[i + k]) for k in range(3))
                worst = max(worst, d)
                over += d > tolerance
        share = 100 * over / (CW * CH)
        bad = share > 0.5
        failed += bad
        print(f"{'DIFF' if bad else 'ok  '} {name:14} worst {worst:3}, {share:5.2f}% over {tolerance}")
    if len(sys.argv) > 4:
        png(sys.argv[4], got)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
