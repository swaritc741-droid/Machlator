#!/usr/bin/env python3
"""Mac programs built for Intel processors, run by the whole runtime (without its graphics) and the x86-64 translator:
a static arm64 Android program under qemu-aarch64 in WSL.

    python tests/test_x86/run_runtime_test.py [program ...] [--build-only]
    python tests/test_x86/run_runtime_test.py --program FILE [arguments]      any x86-64 Mach-O program

The programs are the C, Objective-C and C++ sources in programs/: the NDK's clang compiles them for x86_64-apple-macos
and its lld links them, once with the bind opcodes of old macOS versions and once with chained fixups; the first is also
rewritten into the format from before macOS 10.6 (old_format.py). Each prints
"ok" or "FAIL" lines and ends with "all passed".

OpenGL is one that draws nothing (bench_gl.cpp).

What this cannot tell: speed on a phone, and anything of Metal, sound and the screen."""
import argparse
import concurrent.futures as cf
import os
import pathlib
import re
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parents[1]
RUNTIME = ROOT / "runtime"
CORE = RUNTIME / "third_party" / "aarchx"
SWIFT = HERE.parent / "test_swift"
QEMU = os.environ.get("QEMU_AARCH64", "~/x86/qemu/usr/bin/qemu-aarch64")
sys.path.insert(0, str(HERE))
from old_format import as_before_10_6  # noqa: E402
from run_core_test import ARM, LEFT_OUT, NDK, wsl  # noqa: E402

FOLDERS = ("loader", "objc", "core", "darwin", "frameworks", "audio", "x86", "graphics/gl")
FLAGS = ["--target=aarch64-linux-android34", "-march=armv8.2-a+lse+rcpc", "-std=c++20", "-O1", "-g1", "-w", "-DNDEBUG",
         "-DMLR_X86_LINKED", "-fno-omit-frame-pointer", "-fno-emulated-tls", "-I", str(RUNTIME), "-I", str(RUNTIME / "third_party")]
MAC = ["-w", "-O1", "-fblocks", "-fno-stack-protector", "-fexceptions", "-fobjc-exceptions", "-nostdinc", "-ffreestanding", "-fno-builtin"]


def newest(paths) -> float:
    return max((p.stat().st_mtime for p in paths), default=0)


def run(cmd):
    return subprocess.run([str(c) for c in cmd], capture_output=True, text=True, encoding="utf-8", errors="replace")


def build_bench(out: pathlib.Path) -> pathlib.Path:
    cxx, cc = NDK / "clang++.exe", NDK / "clang.exe"
    (out / "bench").mkdir(parents=True, exist_ok=True)
    folders = [RUNTIME / d for d in FOLDERS]
    core_heads = newest((CORE / "include" / "ocerz").glob("*.h"))
    heads = max(core_heads, newest(p for d in [*folders, SWIFT] for e in ("*.hpp", "*.h", "*.inc", "*.inl") for p in d.glob(e)))
    # how each OpenGL function is called, for bench_host_gl.inl
    notations = "".join(f'{{"{m[2]}", "{m[1]}"}},\n' for m in re.finditer(
        r'\{"([^"]+)", \w+\},\s*// (\w+)', (RUNTIME / "graphics" / "gl" / "gl_signatures.inc").read_text(encoding="utf-8")))
    table = out / "bench" / "gl_notations.inc"
    if not table.exists() or table.read_text(encoding="utf-8") != notations:
        table.write_text(notations, encoding="utf-8", newline="\n")
    heads = max(heads, newest(p for e in ("*.hpp", "*.inl") for p in HERE.glob(e)))
    jobs = []
    for d in folders:
        jobs += [(p, out / "bench" / f"{d.name}_{p.stem}.o", [cxx, *FLAGS], heads) for p in sorted(d.glob("*.cpp"))]
    for p in (HERE / "runtime_bench.cpp", HERE / "bench_gl.cpp", RUNTIME / "graphics" / "vulkan" / "vk_dispatch.cpp", SWIFT / "pc_parts.cpp",
              RUNTIME / "engines" / "java" / "java_native_foundation.cpp", RUNTIME / "engines" / "feral" / "feral_port.cpp",
              RUNTIME / "game" / "game_profile.cpp"):
        jobs.append((p, out / "bench" / f"test_{p.stem}.o", [cxx, *FLAGS, "-I", str(out / "bench")], heads))
    for p in sorted((CORE / "src").glob("*.c")):
        if p.name not in LEFT_OUT:
            jobs.append((p, out / "bench" / f"core_{p.stem}.o", [cc, *ARM, "-std=gnu11"], core_heads))
    for name in ("leaf", "abicall"):
        src, elf = CORE / "src" / f"{name}.s", out / "bench" / f"{name}_elf.s"
        if not elf.exists() or elf.stat().st_mtime < src.stat().st_mtime:
            subprocess.run([sys.executable, str(CORE / "tools" / "macho2elf.py"), str(src), str(elf)], check=True)
        jobs.append((elf, out / "bench" / f"core_{name}_s.o", [cc, *ARM[:2], "-fPIC"], 0))

    def compile_one(job):
        src, obj, cmd, need = job
        if obj.exists() and obj.stat().st_mtime > max(src.stat().st_mtime, need):
            return ""
        r = run([*cmd, "-c", src, "-o", obj])
        if r.returncode and obj.exists():
            obj.unlink()
        return f"{src.name}: {r.stderr[:2500]}" if r.returncode else ""

    with cf.ThreadPoolExecutor(12) as pool:
        failed = [e for e in pool.map(compile_one, jobs) if e]
    if failed:
        sys.exit("\n".join(failed[:6]) + "\nFAILED: the bench does not compile")
    exe, objs = out / "runtime_bench", [j[1] for j in jobs]
    if not exe.exists() or exe.stat().st_mtime < newest(objs):
        rsp = out / "bench" / "objects.rsp"
        rsp.write_text("\n".join(f'"{o.as_posix()}"' for o in objs), encoding="utf-8")
        r = run([cxx, "--target=aarch64-linux-android34", "-static", "-o", exe, f"@{rsp}", "-lz", "-lm", "-Wl,--warn-unresolved-symbols", "-Wl,--build-id=sha1",
                 "-Wl,--error-limit=0", "-Wl,--wrap=dlopen", "-Wl,--wrap=dlsym"])
        missing = sorted({x.split("undefined symbol: ")[1] for x in r.stderr.splitlines() if "undefined symbol: " in x})
        (out / "not_in_the_bench.txt").write_text("\n".join(missing), encoding="utf-8")
        if r.returncode:
            sys.exit(r.stderr[-3000:] + "\nFAILED: the bench does not link")
    return exe


def build_programs(out: pathlib.Path, names) -> list[tuple[str, pathlib.Path]]:
    folder = out / "programs"
    folder.mkdir(exist_ok=True)
    ld = folder / "ld64.lld.exe"  # the NDK's lld is one program for all formats: its name says which one to write
    if not ld.exists():
        for dll in NDK.glob("lib[wx]*.dll"):
            shutil.copyfile(dll, folder / dll.name)
        shutil.copyfile(NDK / "ld.lld.exe", ld)
    made = []
    for src in sorted((HERE / "programs").glob("*.*")):
        if src.suffix not in (".c", ".m", ".cpp", ".mm") or (names and src.stem not in names):
            continue
        # "arm": the same program for Apple silicon, run without the translator. What fails there too is the runtime's.
        for tag, version, arch in (("old", "10.13", "x86_64"), ("new", "14.0", "x86_64"), ("arm", "14.0", "arm64")):
            if arch == "arm64" and "%%rax" in src.read_text(encoding="utf-8"):
                continue
            obj, exe = folder / f"{src.stem}_{tag}.o", folder / f"{src.stem}_{tag}"
            if not exe.exists() or exe.stat().st_mtime < max(src.stat().st_mtime, newest((HERE / "programs").glob("*.h"))):
                std = ["-std=c++20"] if src.suffix in (".cpp", ".mm") else ["-std=gnu11"]
                r = run([NDK / "clang++.exe", *(["-x", {".c": "c", ".m": "objective-c", ".cpp": "c++", ".mm": "objective-c++"}[src.suffix]]),
                         f"--target={arch}-apple-macos{version}", *std, *MAC, "-c", src, "-o", obj])
                if r.returncode:
                    sys.exit(f"{src.name}: {r.stderr[:4000]}")
                r = run([ld, "-arch", arch, "-platform_version", "macos", version, version, "-undefined", "dynamic_lookup",
                         *(["-no_fixup_chains"] if tag == "old" else ["-fixup_chains"]),
                         # low addresses for the program, as LuaJIT wants them
                         *(["-pagezero_size", "10000"] if src.stem == "games" and arch == "x86_64" else []), "-o", exe, obj])
                if r.returncode:
                    sys.exit(f"{src.name}, link: {r.stderr[:4000]}")
            made.append((f"{src.stem} ({tag})", exe))
            if tag == "old":
                oldest = folder / f"{src.stem}_10.5"
                if not oldest.exists() or oldest.stat().st_mtime < max(exe.stat().st_mtime, (HERE / "old_format.py").stat().st_mtime):
                    oldest.write_bytes(as_before_10_6(exe.read_bytes()))
                made.append((f"{src.stem} (10.5)", oldest))
    return made


def cxx_library(out: pathlib.Path) -> pathlib.Path:
    """gnu_cxx_test.cpp as a Mac library (needs g++ in WSL)."""
    lib, src = out / "programs" / "gnu_cxx_test.dylib", HERE / "gnu_cxx_test.cpp"
    tool = ROOT / "tools" / "build_gnu_cxx.py"
    if not lib.exists() or lib.stat().st_mtime < max(src.stat().st_mtime, tool.stat().st_mtime):
        subprocess.run([sys.executable, str(tool), "--test", str(src), str(lib)], check=True, stdout=subprocess.DEVNULL)
    return lib


def start(exe: pathlib.Path, program: str, args, timeout=100, env=""):
    line = " ".join(["OCERZ_JIT_CODE_MB=" + os.environ.get("OCERZ_JIT_CODE_MB", "128"), os.environ.get("X86_TEST_ENV", ""), env, "timeout",
                     str(timeout), QEMU, wsl(exe), program, *args])
    return subprocess.run(["wsl", "-e", "bash", "-c", line], capture_output=True, text=True, encoding="utf-8", errors="replace")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("names", nargs="*")
    ap.add_argument("--out", type=pathlib.Path, default=pathlib.Path(os.environ.get("X86_TEST_OUT", str(ROOT / "work" / "test_x86"))))
    ap.add_argument("--build-only", action="store_true")
    ap.add_argument("--program", nargs=argparse.REMAINDER)
    args = ap.parse_args()
    exe = build_bench(args.out)
    if args.program:
        r = start(exe, args.program[0], args.program[1:], int(os.environ.get("X86_TEST_TIMEOUT", "100")))
        print(r.stdout[-6000:], r.stderr[-5000:], f"exit {r.returncode}", sep="\n")
        return r.returncode
    programs = build_programs(args.out, args.names)
    if args.build_only:
        return 0
    programs = [p for p in programs if p[0] != "gnu_cxx (arm)"]  # that library is for Intel programs only
    extra = [wsl(cxx_library(args.out))] if any(p[0].startswith("gnu_cxx") for p in programs) else []
    bad = 0
    with cf.ThreadPoolExecutor(4) as pool:
        results = list(pool.map(lambda p: start(exe, wsl(p[1]), extra if p[0].startswith("gnu_cxx") else [], env="BENCH_LIBRARIES=" + wsl(
            ROOT / "android-app" / "src" / "main" / "assets" / "x86")), programs))
    for (name, _), r in zip(programs, results):
        lines = r.stdout.splitlines()
        ok = r.returncode == 0 and "all passed" in lines and not any(x.startswith("FAIL") for x in lines)
        print(f"{'passed' if ok else 'FAILED'}  {name}: {sum(x.startswith('ok') for x in lines)} checks, exit {r.returncode}")
        if not ok:
            print("\n".join(x for x in lines if not x.startswith("ok"))[-1500:], r.stderr[-3500:], sep="\n")
        bad += not ok
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
