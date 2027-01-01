#!/usr/bin/env python3
"""BiNit single-instruction differential against the translator in `main`:

  * binit_harness  — every row of a BiNit export line is run by the JIT (BINIT_INTERP=1: by the interpreter)
    and its final state (8 GPRs, flags, mem0) compared with the dataset;
  * diff64         — the same row run twice (interpreter, JIT), the two results
    compared with each other (a disagreement is a JIT bug by construction);
  * FOCACCIA check — an instruction corpus checked against that project's
    symbolic oracle (needs miasm + the FOCACCIA source, see fetch_test_data.py).

Usage:
    python tests/test_x86/fetch_test_data.py
    python tests/test_x86/run_binit_test.py [binit|diff64|focaccia|all] [--max N]

Environment: CLANG, QEMU_AARCH64 (or run on an arm64 host without QEMU).
"""
import os
import pathlib
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CORE = ROOT / "runtime" / "third_party" / "aarchx"
# a folder of its own: run_core_test.py keeps objects of the same names there, built for Android
OUT = pathlib.Path(os.environ.get("X86_TEST_OUT", str(ROOT / "work" / "test_x86"))) / "binit"
DATA = pathlib.Path(os.environ.get("X86_TEST_DATA", str(ROOT / "work" / "test_data")))
CLANG = os.environ.get("CLANG", "clang")
QEMU = os.environ.get("QEMU_AARCH64", "qemu-aarch64")

# the modules the translator needs; the standalone program's own vm.c / mem.c are
# not used (main's mlr_vm.c / mlr_mem.c are), so they are left out
LEFT_OUT = {"vm.c", "mem.c", "loader.c", "stack.c", "blocks.c", "android_bridge.c",
            "android_dylib.c", "android_imports.c", "android_objc.c", "android_run.c",
            "android_syscall.c"}
TARGET = os.environ.get("X86_TEST_TARGET", "--target=aarch64-linux-gnu")
BASE = [TARGET, f"-I{CORE / 'include'}", "-O2", "-w", "-DNDEBUG", "-fPIC", "-march=armv8.2-a+lse+rcpc"]


def run(cmd: list[str], **kw) -> None:
    print("+", " ".join(str(c) for c in cmd))
    subprocess.run([str(c) for c in cmd], check=True, **kw)


def build_objs() -> list[pathlib.Path]:
    obj = OUT / "obj"
    obj.mkdir(parents=True, exist_ok=True)
    objs = []
    for c in sorted((CORE / "src").glob("*.c")):
        if c.name in LEFT_OUT:
            continue
        o = obj / (c.stem + ".o")
        if not o.exists() or o.stat().st_mtime < c.stat().st_mtime:
            extra = []
            if c.name in ("mlr_heap.c", "mlr_mem.c", "mlr_vm.c", "mlr_host.c"):
                extra = ["-D_GNU_SOURCE"]
            if c.name == "mlr_host.c":
                extra += ["-include", str(HERE / "aarchx_funopen.h")]
            run([CLANG, *BASE, *extra, "-std=gnu11", "-c", c, "-o", o])
        objs.append(o)
    for name in ("leaf", "abicall"):
        src, elf, o = CORE / "src" / f"{name}.s", OUT / f"{name}_elf.s", obj / f"{name}.o"
        if not elf.exists() or elf.stat().st_mtime < src.stat().st_mtime:
            run([sys.executable, str(CORE / "tools" / "macho2elf.py"), str(src), str(elf)])
        if not o.exists() or o.stat().st_mtime < elf.stat().st_mtime:
            run([CLANG, *BASE, "-c", elf, "-o", o])
        objs.append(o)
    compat_o = OUT / "obj" / "aarchx_glibc_compat.o"
    if not compat_o.exists() or compat_o.stat().st_mtime < (HERE / "aarchx_glibc_compat.c").stat().st_mtime:
        run([CLANG, *BASE, "-c", HERE / "aarchx_glibc_compat.c", "-o", compat_o])
    objs.append(compat_o)
    return objs


def link(objs: list[pathlib.Path], src: pathlib.Path, name: str) -> pathlib.Path:
    exe = OUT / name
    o = OUT / "obj" / (src.stem + ".o")
    if not o.exists() or o.stat().st_mtime < src.stat().st_mtime:
        run([CLANG, *BASE, "-c", src, "-o", o])
    run([CLANG, "-static", *objs, o, "-lm", "-lpthread", "-o", exe])
    return exe


def cases_file(maxn: int) -> pathlib.Path:
    out = OUT / (f"cases_{maxn}.txt" if maxn else "cases.txt")
    if out.exists() and out.stat().st_size > 0:
        return out
    run([sys.executable, str(HERE / "binit_export.py"), str(DATA / "binit"), str(out), "--all",
         "--shard", "0/1"] + (["--limit", str(maxn)] if maxn else []))
    return out


def run_exe(exe: pathlib.Path, *args: str) -> bool:
    cmd = [exe, *args] if not QEMU else [QEMU, exe, *args]
    print("+", " ".join(str(c) for c in cmd))
    return subprocess.run([str(c) for c in cmd], check=False).returncode == 0


def main() -> int:
    which = sys.argv[1] if len(sys.argv) > 1 else "all"
    maxn = 0
    if "--max" in sys.argv:
        maxn = int(sys.argv[sys.argv.index("--max") + 1])
    OUT.mkdir(parents=True, exist_ok=True)
    objs = build_objs()
    good = True
    if which in ("binit", "diff64", "all"):
        cases = cases_file(maxn)
    if which in ("binit", "all"):
        exe = link(objs, HERE / "binit_harness.c", "binit_harness")
        good &= run_exe(exe, str(cases), "0")
    if which in ("diff64", "all"):
        exe = link(objs, HERE / "diff64.c", "diff64")
        good &= run_exe(exe, str(cases), "0")
    if which in ("focaccia", "all"):
        fx = link(objs, HERE / "fxstep.c", "fxstep")
        fc = DATA / "focaccia"
        corpus = OUT / "focaccia_corpus.txt"
        if not corpus.exists():
            run([sys.executable, str(HERE / "gen_corpus.py"), str(corpus)])
        with open(OUT / "focaccia_cases.jsonl", "wb") as f:
            subprocess.run([str(c) for c in ([QEMU] if QEMU else []) + [fx, corpus]], stdout=f, check=True)
        run([sys.executable, str(HERE / "focaccia_check.py"), str(fc), str(OUT / "focaccia_cases.jsonl")])
    return 0 if good else 1


if __name__ == "__main__":
    sys.exit(main())
