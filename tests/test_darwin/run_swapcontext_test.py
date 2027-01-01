#!/usr/bin/env python3
"""swapcontext's arm64 assembly, extracted unchanged from runtime/darwin/darwin_libsystem_ext.cpp and adapted
only for Mach-O (drop ELF .type/.size, add the platform's leading underscore). Runs on this arm64 Mac with two
makecontext coroutines. When the production symbol or registration is absent the test still builds and fails at its own
assertions.

    python3 tests/test_darwin/run_swapcontext_test.py
"""

from __future__ import annotations

import ast
import platform
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "swapcontext_test"
SOURCE = ROOT / "runtime" / "darwin" / "darwin_libsystem_ext.cpp"

SYMBOLS = [
    "mlr_darwin_getcontext",
    "mlr_darwin_setcontext",
    "mlr_darwin_swapcontext",
    "mlr_darwin_makecontext",
    "mlr_makecontext_stk",
    "mlr_ctx_restore",
    "mlr_ctx_start",
    "mlr_ctx_fill",
    "mlr_ctx_done",
]


def context_asm() -> str:
    text = SOURCE.read_text(encoding="utf-8")
    block = re.search(r"__asm__\((.*?)\);", text, re.S)
    if not block:
        raise SystemExit("no inline assembly block found in darwin_libsystem_ext.cpp")
    literals = re.findall(r'"(?:[^"\\]|\\.)*"', block.group(1))
    asm = "".join(ast.literal_eval(x) for x in literals)
    out = []
    keeping = False
    for line in asm.splitlines():
        if line.startswith(".globl mlr_darwin_getcontext"):
            keeping = True
        if keeping and line.startswith(".globl mlr_darwin_sem_open"):
            break
        if keeping:
            out.append(line)
    if not out:
        raise SystemExit("the context assembly was not found in darwin_libsystem_ext.cpp")
    return "\n".join(out) + "\n"


def macho_adapt(asm: str) -> str:
    without_elf = "\n".join(line for line in asm.splitlines() if not re.match(r"\s*\.(type|size)(?:\s|$)", line)) + "\n"
    adapted = without_elf
    for name in sorted(SYMBOLS, key=len, reverse=True):
        adapted = re.sub(rf"(?<![A-Za-z0-9_]){re.escape(name)}(?![A-Za-z0-9_])", "_" + name, adapted)
    return adapted


def main() -> int:
    if sys.platform != "darwin" or platform.machine() != "arm64":
        print("swapcontext: needs an arm64 macOS host")
        return 2
    clang = shutil.which("clang++")
    if not clang:
        raise SystemExit("clang++ not found")
    asm = context_asm()
    have_swap = re.search(r"^mlr_darwin_swapcontext:", asm, re.M) is not None
    registered = re.search(r'reg\(sys,\s*"_swapcontext",\s*&mlr_darwin_swapcontext\s*\)', SOURCE.read_text()) is not None
    WORK.mkdir(parents=True, exist_ok=True)
    context_s = WORK / "context.s"
    context_o = WORK / "context.o"
    exe = WORK / "swapcontext_test"
    context_s.write_text(macho_adapt(asm), encoding="utf-8")
    build_asm = subprocess.run([clang, "-c", str(context_s), "-o", str(context_o)])
    if build_asm.returncode:
        return build_asm.returncode
    cmd = [clang, "-std=c++20", "-O1", "-Wall", "-Wextra",
           f"-DMLR_HAVE_SWAPCONTEXT={1 if have_swap else 0}",
           f"-DMLR_SWAPCONTEXT_REGISTERED={1 if registered else 0}",
           str(TEST_DIR / "swapcontext_test.cpp"), str(context_o), "-o", str(exe)]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode:
        return build.returncode
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
