#!/usr/bin/env python3
"""Checks of runtime/darwin that need neither a phone nor WSL (zig c++ on this PC):

  icmp_dgram_test    runtime/darwin/icmp_dgram.hpp: ping replies as macOS gives them
  clock_wait_test    runtime/darwin/clock_wait.hpp: which clock reads are busy waiting and get a sleep
  shell_open_test    runtime/darwin/shell_open.hpp: sh -c "sleep 3; open <app>", a game starting itself again
  memory_pressure_test runtime/darwin/memory_pressure.hpp: when a program hears that memory runs low
  swift_ticks_test   runtime/darwin/swift_ticks.hpp: the deadlines of Swift's concurrency library, in ticks on ARM
  this returned      every C++ constructor and destructor the runtime offers to games returns the object, as Apple's arm64
                     ABI wants (ThisReturning in libcxx_layout.hpp): read from the sources

    python tests/test_darwin/run_pure_logic_test.py
"""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
DARWIN = ROOT / "runtime" / "darwin"
WORK = ROOT / "work" / "darwin_pure_logic_test"


def cpp_test(name: str) -> bool:
    zig = shutil.which("zig")
    if not zig:
        raise SystemExit("zig not found")
    WORK.mkdir(parents=True, exist_ok=True)
    exe = WORK / (name + (".exe" if sys.platform == "win32" else ""))
    subprocess.run([zig, "c++", "-std=c++20", "-O1", "-Wall", "-Wextra", str(TEST_DIR / f"{name}.cpp"), "-o", str(exe)],
                   check=True)
    return subprocess.run([str(exe)]).returncode == 0


def this_returned() -> bool:
    """A name registered for games (two leading underscores) that ends a nested name with C1 / C2 / D1 / D2."""
    texts = {p: p.read_text(encoding="utf-8") for p in sorted(DARWIN.glob("*.cpp")) + sorted(DARWIN.glob("*.inl"))}
    everything = "\n".join(texts.values())
    wrapper = re.search(r"#define MLR_CXX_THIS_\(.*?\n    \}\n", everything, re.S)
    wrapped_macro = wrapper is not None and "returning_this<" in wrapper.group(0)
    total, bad = 0, []
    for path, text in texts.items():
        for m in re.finditer(r'\b(\w+)\(\s*(?:"_ZN\w+",\s*)?"(__ZN\w*?[CD][12][EI]\w*)"\s*(?:,\s*([^;]+?))?\);?\s*\n', text):
            macro, name, target = m.groups()
            total += 1
            if macro == "MLR_CXX_THIS":
                ok = wrapped_macro
            elif target is None:
                ok = False
            elif "ThisReturning<" in target:
                ok = True
            else:  # a function of the runtime's own that returns the object itself
                own = re.fullmatch(r"&(\w+)", target.strip())
                ok = own is not None and re.search(rf"^void\* {own.group(1)}\((?:\w+::)*\w+\*? ?\w*", everything, re.M) is not None
            if not ok:
                bad.append(f"{path.name}:{text.count(chr(10), 0, m.start()) + 1}: {name} -> {target}")
    print(f"constructors and destructors for games: {total}, without the object returned: {len(bad)}")
    for b in bad:
        print("  ", b)
    named = len(re.findall(r'"__ZN\w*[CD][12][EI]\w*"', everything))
    if named != total:
        print(f"  {named} such names in the sources, {total} understood: the pattern above misses some")
    return total == named and total > 0 and not bad


def main() -> int:
    ok = cpp_test("icmp_dgram_test")
    ok = cpp_test("clock_wait_test") and ok
    ok = cpp_test("shell_open_test") and ok
    ok = cpp_test("memory_pressure_test") and ok
    ok = cpp_test("swift_ticks_test") and ok
    ok = this_returned() and ok
    print("pure logic: OK" if ok else "pure logic: FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
