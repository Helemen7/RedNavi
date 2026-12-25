#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7

"""The kexts read rednavi_* boot-args only through rn_boot_args.h, and docs/BOOT_ARGS.md lists each one, with its default. Run with `make test`."""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCES = ["RedNavi/kern_probe.cpp", "RedNaviFB/kern_fb.cpp", "RedNaviAccel2/kern_accel2.cpp", "RedNavi/display_policy_io.h"]

header = (ROOT / "RedNavi/rn_boot_args.h").read_text()
defaults = dict(re.findall(r'\{"(rednavi_\w+)", (\d+)\}', header))
read = {"rednavi_safe"}
errors = []
for name in SOURCES:
    text = (ROOT / name).read_text()
    if re.search(r'PE_parse_boot_argn\s*\(', text):
        errors.append(f"{name} calls PE_parse_boot_argn itself")
    read |= set(re.findall(r'(?:bootArg|rn_boot_arg)\([^"]*"(rednavi_\w+)"', text))

# A row of a table in the doc starts with | `name` or | `name=value`: the value of a default is the one of the header.
doc = {}
for line in (ROOT / "docs/BOOT_ARGS.md").read_text().splitlines():
    m = re.match(r'\| `(rednavi_\w+)(?:=(\d+))?`', line)
    if m:
        if m[1] in doc:
            errors.append(f"{m[1]} has two rows in docs/BOOT_ARGS.md")
        doc[m[1]] = m[2]
errors += [f"{n} is not in docs/BOOT_ARGS.md" for n in sorted(read - doc.keys())]
errors += [f"{n} is in docs/BOOT_ARGS.md but no kext reads it" for n in sorted(doc.keys() - read)]
errors += [f"{n} has a default but no kext reads it" for n in sorted(defaults.keys() - read)]
errors += [f"{n}: the doc says default {doc.get(n)}, the header {v}" for n, v in defaults.items() if doc.get(n) != v]
errors += [f"{n}: the doc gives a default, the header has none" for n, v in doc.items() if v is not None and n not in defaults]
for e in errors:
    print("FAIL", e)
print(f"boot_args_doc_test: {len(read)} boot-args, {len(defaults)} defaults, {len(errors)} error(s)")
sys.exit(bool(errors))
