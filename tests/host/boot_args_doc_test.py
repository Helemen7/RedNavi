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
def table(name):
    """The {"rednavi_x", N} entries of one defaults table of the header."""
    m = re.search(r'kRNBootDefaults' + name + r'\[\] = \{(.*?)\n\};', header, re.S)
    return dict(re.findall(r'\{"(rednavi_\w+)", (\d+)\}', m[1])) if m else {}
defaults = table("")             # the Navi 32 table: the "default" of a row of the doc
defaults33 = table("Navi33")     # the RX 7600 table: the list in the section "On the RX 7600"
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
# The RX 7600 defaults are listed as `rednavi_x=N` in one paragraph of their section (a table row would be a second row of the same name).
doctext = (ROOT / "docs/BOOT_ARGS.md").read_text()
sec = re.search(r'^### On the RX 7600\n(.*?)(?=^#)', doctext, re.S | re.M)
listed = dict(re.findall(r'`(rednavi_\w+)=(\d+)`', sec[1])) if sec else {}
if not defaults33:
    errors.append("no kRNBootDefaultsNavi33 table in rn_boot_args.h")
errors += [f"{n} has an RX 7600 default but no kext reads it" for n in sorted(defaults33.keys() - read)]
errors += [f"{n}: RX 7600 default {v} is not listed in docs/BOOT_ARGS.md as {n}={v}" for n, v in defaults33.items() if listed.get(n) != v]
errors += [f"{n}={v} is listed for the RX 7600 but its table does not have it" for n, v in listed.items() if defaults33.get(n) != v]
for e in errors:
    print("FAIL", e)
print(f"boot_args_doc_test: {len(read)} boot-args, {len(defaults)} defaults, {len(defaults33)} RX 7600 defaults, {len(errors)} error(s)")
sys.exit(bool(errors))
