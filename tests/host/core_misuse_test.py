# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 szaaamerik and RedNavi contributors
"""What compat/include/rn/core.h must refuse to compile, each case with the diagnostic that proves it was refused for the right reason."""
import pathlib
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

ROOT = pathlib.Path(__file__).resolve().parents[2]
PRELUDE = """#include <rn/core.h>
struct S { int a; };
struct Dtor { ~Dtor(); };
rn::Result<int> f();
void use(rn::Locked<S> &l, rn::Span<const int> c, rn::Ref<S> &r, rn::Buffer<int> &b) { (void)l; (void)c; (void)r; (void)b; %s }
"""
CASES = {
    "valid code": ("auto g = l.lock(); g->a = 1; if (auto v = f()) g->a = v.value();", None),
    "ignored Result": ("f();", "nodiscard"),
    "ignored init()": ("l.init();", "nodiscard"),
    "Result used as its value": ("int v = f(); (void)v;", "no viable conversion"),
    "lock without a name": ("l.lock();", "nodiscard"),
    "state through a temporary guard": ("l.lock()->a = 1;", "deleted"),
    "copied lock": ("rn::Locked<S> two(l);", "deleted"),
    "Span over device memory": ("volatile int v[2] = {}; rn::Span<volatile int> s(v);", "device memory"),
    "write through Span<const>": ("c[0] = 1;", "const"),
    "copied Ref": ("rn::Ref<S> two(r);", "deleted"),
    "copied Buffer": ("rn::Buffer<int> two(b);", "deleted"),
    "Buffer of objects with destructors": ("rn::Buffer<Dtor> d;", "no constructors or destructors"),
}


def compile_case(item):
    name, (body, want) = item
    done = subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-fsyntax-only", "-I", str(ROOT / "compat/include"), "-x", "c++", "-"],
                          input=PRELUDE % body, capture_output=True, text=True)
    if want is None:
        return None if done.returncode == 0 else f"FAIL {name}: does not compile\n{done.stderr}"
    if done.returncode == 0:
        return f"FAIL {name}: compiles"
    return None if want in done.stderr else f"FAIL {name}: refused for another reason\n{done.stderr}"


with ThreadPoolExecutor() as pool:
    failed = [r for r in pool.map(compile_case, CASES.items()) if r]
print("\n".join(failed) if failed else f"core misuse tests passed ({len(CASES)} cases)")
sys.exit(1 if failed else 0)
