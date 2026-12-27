#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 Helemen7
"""Writes the licence texts of the crates compiled into librn_m2rt.dylib (LICENSES/third-party/Rust-crates-m2rt.txt). Run it again when Cargo.lock moves.

usage: python3 tools/gen_rust_licences.py path/to/rn-air2spirv/rn-m2rt > LICENSES/third-party/Rust-crates-m2rt.txt
"""
import json, pathlib, re, subprocess, sys

crate = sys.argv[1]
run = lambda *a: subprocess.run(['cargo', *a], cwd=crate, check=True, capture_output=True, text=True).stdout
used = {tuple(line.split()[:2]) for line in run('tree', '-e', 'normal', '--prefix', 'none', '--target', 'x86_64-apple-darwin', '--locked').splitlines() if line}
out = []
for p in sorted(json.loads(run('metadata', '--format-version', '1', '--locked'))['packages'], key=lambda p: p['name']):
    if (p['name'], 'v' + p['version']) not in used or 'LGPL-3.0' in p['license']:      # metal2vulkan and our own crate are under the LGPL, whose text is here already
        continue
    folder = pathlib.Path(p['manifest_path']).parent
    names = sorted(f for f in folder.iterdir() if re.match(r'(LICEN[SC]E|COPYING)', f.name, re.I))
    if 'MIT' in p['license']:
        found = [f for f in names if 'MIT' in f.name.upper()] or [f for f in names if 'Permission is hereby granted' in f.read_text()]
    elif p['license'] == 'ISC':
        found = names
    else:
        sys.exit(f"{p['name']}: licence {p['license']} is not handled")
    if not found:
        sys.exit(f"{p['name']}: no licence text in {folder}")
    out.append(f"==== {p['name']}-{p['version']} ({'ISC' if p['license'] == 'ISC' else 'MIT'}) ====\n\n{found[0].read_text().strip()}\n")
print('The crates compiled into librn_m2rt.dylib, used under the licence named with each. The Rust standard library is in Rust-crates.txt.\n')
print('\n'.join(out), end='')
