#!/usr/bin/env python3
"""The x86-64 translator's core under qemu-aarch64 in WSL: compiles runtime/third_party/aarchx and the two sides of the
test with the NDK, links a static arm64 program and runs it.

usage: run_core_test.py [number of one test] [memory order 0..2]
"""
import concurrent.futures as cf
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
CORE = ROOT / "runtime" / "third_party" / "aarchx"
OUT = Path(os.environ.get("X86_TEST_OUT", str(ROOT / "work" / "test_x86")))
NDK = Path(os.environ.get("ANDROID_NDK_BIN", os.path.expandvars(
    r"%LOCALAPPDATA%\Android\Sdk\ndk\26.3.11579264\toolchains\llvm\prebuilt\windows-x86_64\bin")))
CLANG = NDK / "clang.exe"
QEMU = os.environ.get("QEMU_AARCH64", "~/x86/qemu/usr/bin/qemu-aarch64")
# the original's own way of running a program, which Machlator does without
LEFT_OUT = {"vm.c", "mem.c", "loader.c", "stack.c", "blocks.c", "android_bridge.c", "android_dylib.c", "android_imports.c",
            "android_objc.c",  "android_run.c", "android_syscall.c"}
ARM = ["--target=aarch64-linux-android31", "-march=armv8.2-a+lse+rcpc", "-O2", "-w", "-Werror=implicit-function-declaration",
       "-fno-omit-frame-pointer", "-gline-tables-only", "-DNDEBUG", f"-I{CORE / 'include'}", "-fPIC"]


def wsl(path: Path) -> str:
    p = str(path.resolve()).replace("\\", "/")
    return "/mnt/" + p[0].lower() + p[2:]


def build(cmd: list[str], out: Path, needs: list[Path]) -> None:
    if out.exists() and all(out.stat().st_mtime > n.stat().st_mtime for n in needs):
        return
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, errors="replace")
    if r.returncode:
        if out.exists():
            out.unlink()
        sys.exit(f"{out.name}:\n{r.stderr[:4000]}")


def main() -> None:
    OUT.mkdir(parents=True, exist_ok=True)
    heads = sorted((CORE / "include" / "ocerz").glob("*.h")) + [HERE / "core_test.h"]
    jobs = []
    for c in sorted((CORE / "src").glob("*.c")):
        if c.name not in LEFT_OUT:
            jobs.append((c, OUT / f"{c.stem}.o"))
    jobs.append((HERE / "core_host.c", OUT / "core_host.o"))
    with cf.ThreadPoolExecutor(8) as pool:
        list(pool.map(lambda j: build([CLANG, *ARM, "-std=gnu11", "-c", j[0], "-o", j[1]], j[1], [j[0], *heads]), jobs))
    objs = [o for _, o in jobs]
    for name in ("leaf", "abicall"):
        src, elf, obj = CORE / "src" / f"{name}.s", OUT / f"{name}_elf.s", OUT / f"{name}_s.o"
        if not elf.exists() or elf.stat().st_mtime < src.stat().st_mtime:
            subprocess.run([sys.executable, str(CORE / "tools" / "macho2elf.py"), str(src), str(elf)], check=True)
        build([CLANG, *ARM[:2], "-fPIC", "-c", elf, "-o", obj], obj, [elf])
        objs.append(obj)
    guest = OUT / "core_guest"
    build([CLANG, "--target=x86_64-unknown-linux-gnu", "-fuse-ld=lld", "-O2", "-w", "-ffreestanding", "-fno-stack-protector", "-nostdlib", "-static",
           "-fno-pic", "-mcmodel=large", "-Wl,--image-base=0x300000000", "-Wl,-e,entry", HERE / "core_guest.c", "-o", guest], guest,
          [HERE / "core_guest.c", HERE / "core_test.h"])
    exe = OUT / "core_test"
    build([CLANG, "--target=aarch64-linux-android31", "-static", *objs, "-lm", "-o", exe], exe, objs)
    args = " ".join(sys.argv[1:])
    r = subprocess.run(["wsl", "-e", "bash", "-c",
                        f"cd {wsl(OUT)} && OCERZ_JIT_CODE_MB=64 {os.environ.get('X86_TEST_ENV', '')} timeout 240 {QEMU} ./core_test ./core_guest {args}"],
                       capture_output=True, text=True, errors="replace")
    print(r.stdout[-6000:], r.stderr[-2000:], f"exit {r.returncode}", sep="\n")
    sys.exit(r.returncode != 0)


if __name__ == "__main__":
    main()
