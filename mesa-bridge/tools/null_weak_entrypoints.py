#!/usr/bin/env python3
"""Replace unimplemented weak Vulkan dispatch entrypoints with NULL in Mesa's
generated *_entrypoints.c tables (radv, vk_common, vk_cmd_enqueue, wsi_common)
so libvulkan_radeon.dylib links on macOS without `-Wl,-undefined,dynamic_lookup`,
enabling LC_DYLD_CHAINED_FIXUPS (~200x faster dlopen: ~500 ms -> ~2.5 ms).

Usage:
  1. Run `ninja -C build -k 0 || true` so generated *_entrypoints.c and object
     files are built.
  2. Run:
       python3 mesa-bridge/tools/null_weak_entrypoints.py path/to/mesa/build
  3. Re-run `ninja -C path/to/mesa/build` to link libvulkan_radeon.dylib cleanly.
"""
import os
import re
import subprocess
import sys
from pathlib import Path

ENTRYPOINT_FILES = [
    "src/amd/vulkan/radv_entrypoints.c",
    "src/vulkan/runtime/vk_common_entrypoints.c",
    "src/vulkan/runtime/vk_cmd_enqueue_entrypoints.c",
    "src/vulkan/wsi/wsi_common_entrypoints.c",
]


def collect_defined_symbols(build_dir: Path) -> set[str]:
    targets = []
    for root, _, files in os.walk(build_dir):
        for fn in files:
            if fn.endswith((".o", ".a")) and "_entrypoints.c.o" not in fn:
                targets.append(os.path.join(root, fn))
    if not targets:
        raise SystemExit(f"No .o/.a files found under {build_dir}; run ninja first.")
    defined = set()
    for i in range(0, len(targets), 200):
        out = subprocess.check_output(
            ["nm", "-g", "-U", "--defined-only"] + targets[i : i + 200],
            stderr=subprocess.DEVNULL,
            text=True,
            errors="ignore",
        )
        for line in out.splitlines():
            parts = line.split()
            if len(parts) >= 3 and parts[1] in ("T", "D", "S", "B", "C", "R"):
                sym = parts[2]
                defined.add(sym[1:] if sym.startswith("_") else sym)
    return defined


def null_file(ep_file: Path, defined: set[str], pat: re.Pattern) -> int:
    src = ep_file.read_text()
    replaced = 0

    def repl(m: re.Match) -> str:
        nonlocal replaced
        sym = m.group(2)
        if sym in ("NULL", "vk_entrypoint_stub") or sym in defined:
            return m.group(0)
        replaced += 1
        return f"{m.group(1)}NULL{m.group(3)}"

    dst = pat.sub(repl, src)
    orig = ep_file.with_suffix(".c.orig")
    if not orig.exists():
        orig.write_text(src)
    ep_file.write_text(dst)
    return replaced


def main() -> int:
    if len(sys.argv) != 2:
        print(f"Usage: {sys.argv[0]} <mesa-build-dir>", file=sys.stderr)
        return 2
    build_dir = Path(sys.argv[1])
    defined = collect_defined_symbols(build_dir)
    pat = re.compile(r"^(\s*\.\w+\s*=\s*)([A-Za-z_][A-Za-z0-9_]*)(,\s*)$", re.MULTILINE)
    total = 0
    found = 0
    for rel in ENTRYPOINT_FILES:
        ep_file = build_dir / rel
        if ep_file.is_file():
            found += 1
            n = null_file(ep_file, defined, pat)
            total += n
            print(f"{rel}: nulled {n} entries")
    if not found:
        print(f"No *_entrypoints.c files found under {build_dir}", file=sys.stderr)
        return 1
    print(f"Total: nulled {total} unimplemented weak entrypoint references")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
