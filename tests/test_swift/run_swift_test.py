#!/usr/bin/env python3
"""The Swift bench: Swift's own libraries for macOS, loaded and used by the runtime's loader and ObjC runtime, on a PC.

    python tests/test_swift/run_swift_test.py [case or program ...] [--lib DIR] [--toolchain DIR] [--out DIR] [--build-only]
    python tests/test_swift/run_swift_test.py --arm64
    python tests/test_swift/run_swift_test.py --program FILE [arguments]

--foundation runs them with the runtime's own Foundation and the rest of its frameworks registered, as on a phone: the
Swift library finds NSString, NSArray and NSError then. --arm64 only builds the programs for arm64, into work/swift/programs/arm64; with --app also SwiftTest.app there, all of them in one
Mac program for a run on a phone (its log has the results). The last form runs a
whole Mach-O program (a path inside WSL) with its arguments.

A static x86-64 Android program (NDK clang) made of the runtime without its graphics loads the x86-64 half of the
universal libraries of swift.org's toolchain for macOS and runs in WSL. The libraries are not part of the repository:
put libswiftCore.dylib and the others into work/swift/macosx (usr/lib/swift/macosx of the toolchain's package). Without
them the test says so and passes.

The programs in programs/ are Swift. The toolchain's own compiler for macOS builds them, and it too runs on the bench:
usr/bin/swift-frontend with usr/lib/swift and usr/lib/clang of the same package, put into work/swift/toolchain (without
it only the cases run). The NDK's lld links them.

What this cannot tell: anything about arm64 (the runtime's own objc_msgSend, Swift's pointer masks there)."""
import argparse
import concurrent.futures as cf
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
RUNTIME = ROOT / "runtime"
# What is arm64 assembly in the runtime's sources is left out of the copy the bench compiles: the blocks at file scope
# (objc_msgSend, setjmp, functions with a variable number of arguments: swift_bench.cpp and pc_parts.cpp have their
# own) and the cache maintenance instructions.
ARM_BLOCK = re.compile(r'(?ms)^__asm__\(.*?\);[ \t]*$')
ARM_CACHE = re.compile(r'__asm__ volatile\("(?:dc cvac|dsb ish)[^;]*;')
CASES = ["load", "core", "objects", "threads", "system"]  # system: nothing of Swift, what a .NET program asks the system for
BARE = "-disable-objc-attr-requires-foundation-module"  # @objc without Foundation
SDK = ["-Xcc", "-fmodule-map-file=@R/sdk/module.modulemap"]
# name: options of the compiler, libraries of ours it links
PROGRAMS = {
    "language": ([], []),
    "concurrency": (["-swift-version", "6"], []),
    "resilience": ([BARE], ["shapeskit"]),
    "libraries": (["-swift-version", "6", "-enable-bare-slash-regex", *SDK], []),
    "bridge": ([BARE, *SDK], []),
    "containers": ([BARE, *SDK], []),
}
NEEDS_FOUNDATION = {"bridge", "containers", "system"}
NOT_YET = set()  # run only by name


def clang() -> pathlib.Path:
    sdk = pathlib.Path(os.environ.get("ANDROID_HOME") or os.path.expandvars(r"%LOCALAPPDATA%\Android\Sdk"))
    for ndk in sorted((sdk / "ndk").glob("26.*"), reverse=True):
        c = ndk / "toolchains/llvm/prebuilt/windows-x86_64/bin/clang++.exe"
        if c.exists():
            return c
    sys.exit("no NDK 26 found")


def wsl(path: pathlib.Path) -> str:
    p = path.resolve().as_posix()
    return f"/mnt/{p[0].lower()}{p[2:]}"


def quiet(text: str) -> str:
    skip = re.compile(r"MLR_FS\] \w+ failed|Weak import unresolved|zlib: libz|sqlite: libmlr|___truncsfhf2|MLR_MEM\] mmap flag")
    return "\n".join(line for line in text.splitlines() if not skip.search(line))


class Toolchain:
    """Builds the programs with the toolchain's compiler, which runs on the bench."""

    def __init__(self, bench, lib, folder, out, arch):
        self.bench, self.lib, self.folder, self.arch = bench, lib, folder, arch
        self.out = out / "programs" / arch
        self.out.mkdir(parents=True, exist_ok=True)
        # The NDK's lld is one program for all formats: its name says which one to write.
        self.ld = out / "ld/ld64.lld.exe"
        if not self.ld.exists():
            self.ld.parent.mkdir(exist_ok=True)
            ndk = max((clang().parents[6]).glob("*/toolchains/llvm/prebuilt/windows-x86_64/bin/ld.lld.exe"))
            for dll in ndk.parent.glob("lib[wx]*.dll"):
                shutil.copyfile(dll, self.ld.parent / dll.name)
            shutil.copyfile(ndk, self.ld)

    def build(self, name, options=(), libraries=(), library=False, part=False):
        source = HERE / "programs" / f"{name}.swift"
        object = ("part_" if part else "") + name
        res = self.folder / "usr/lib/swift"
        cmd = ["wsl", "-e", wsl(self.bench), wsl(self.lib), "program", wsl(self.folder / "usr/bin/swift-frontend"), "-frontend",
               "-c", wsl(source), "-target", f"{self.arch}-apple-macosx15.0", "-module-name", name, "-resource-dir", wsl(res),
               "-module-cache-path", wsl(self.out) + "/cache", "-I", wsl(self.out),
               *[o.replace("@R", wsl(HERE / "programs")) for o in options], "-o", wsl(self.out) + f"/{object}.o"]
        if part:
            cmd += ["-D", "PART"]
        if library:
            cmd += ["-enable-library-evolution", BARE, "-emit-module-path", wsl(self.out) + f"/{name}.swiftmodule",
                    "-module-link-name", name]
        if library or re.search(r"(?m)^@main", source.read_text(encoding="utf-8")):  # no code outside of functions
            cmd.append("-parse-as-library")
        r = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=120)
        if r.returncode:
            return f"{name}: the compiler ended with {r.returncode}\n" + quiet(r.stdout + r.stderr)[-5000:]
        made = self.out / (f"lib{name}.dylib" if library else f"part_{name}.dylib" if part else name)
        r = subprocess.run([str(self.ld), "-arch", self.arch, "-platform_version", "macos", "15.0", "15.0", "-undefined",
                            "dynamic_lookup", *(["-dylib", "-install_name", f"@executable_path/{made.name}"] if library or part else []),
                            f"-L{res / 'macosx'}", f"-L{self.out}", "-o", str(made), str(self.out / f"{object}.o"), "-lswiftCore",
                            *[f"-l{x}" for x in libraries]], capture_output=True, text=True, errors="replace")
        return f"{name}: the linker ended with {r.returncode}\n{r.stderr[-3000:]}" if r.returncode else ""


PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>SwiftTest</string>
<key>CFBundleIdentifier</key><string>machlator.test.swift</string>
<key>CFBundleName</key><string>SwiftTest</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>1</string>
</dict></plist>
"""


def one_slice(data: bytes, cpu: int) -> bytes:
    """The slice of a universal library for one processor."""
    if data[:4] != b"\xca\xfe\xba\xbe":
        return data
    for i in range(struct.unpack(">I", data[4:8])[0]):
        kind, _, offset, size, _ = struct.unpack(">5I", data[8 + 20 * i:28 + 20 * i])
        if kind == cpu:
            return data[offset:offset + size]
    sys.exit("no code for this processor in the library")


def make_app(tools, folder: pathlib.Path) -> str:
    """SwiftTest.app: everything.swift with the programs as its libraries, and Swift's own in Contents/Frameworks."""
    parts = [p for p in PROGRAMS if p not in NOT_YET]
    if error := next(filter(None, (tools.build(p, *PROGRAMS[p], part=True) for p in parts)), "") or tools.build("everything"):
        return error
    app = folder / "SwiftTest.app"
    if app.exists():
        shutil.rmtree(app)
    (app / "Contents/MacOS").mkdir(parents=True)
    (app / "Contents/Frameworks").mkdir()
    (app / "Contents/Info.plist").write_text(PLIST, encoding="utf-8", newline="\n")
    shutil.copyfile(tools.out / "everything", app / "Contents/MacOS/SwiftTest")
    for made in [*(f"part_{p}.dylib" for p in parts), "libshapeskit.dylib"]:
        shutil.copyfile(tools.out / made, app / "Contents/MacOS" / made)
    for lib in tools.lib.glob("*.dylib"):
        thin = one_slice(lib.read_bytes(), 0x0100000C if tools.arch == "arm64" else 0x01000007)
        (app / "Contents/Frameworks" / lib.name).write_bytes(thin)
    return ""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("cases", nargs="*", help=" ".join([*CASES, *PROGRAMS]))
    ap.add_argument("--lib", type=pathlib.Path, default=ROOT / "work/swift/macosx")
    ap.add_argument("--out", type=pathlib.Path, default=ROOT / "work/swift/bench")
    ap.add_argument("--toolchain", type=pathlib.Path, default=ROOT / "work/swift/toolchain")
    ap.add_argument("--build-only", action="store_true")
    ap.add_argument("--arm64", action="store_true")
    ap.add_argument("--foundation", action="store_true")
    ap.add_argument("--app", action="store_true")
    ap.add_argument("--program", nargs=argparse.REMAINDER)
    args = ap.parse_args()
    if not (args.lib / "libswiftCore.dylib").exists():
        print(f"SKIPPED: no Swift libraries in {args.lib}")
        return 0
    cxx = clang()
    own = pathlib.Path(__file__)
    args.out.mkdir(parents=True, exist_ok=True)
    flags = ["--target=x86_64-linux-android34", "-std=c++20", "-O1", "-g1", "-w", "-DMLR_TEST_GUEST_X86_64",
             "-fno-omit-frame-pointer", "-I", str(RUNTIME), "-I", str(RUNTIME / "third_party")]
    folders = [RUNTIME / d for d in ("loader", "objc", "core", "darwin", "frameworks", "audio")]
    # av_media.cpp: NEON
    sources = [p for d in folders for p in sorted(d.glob("*.cpp")) if p.name != "av_media.cpp"] + sorted(HERE.glob("*.cpp"))
    headers = [p for e in ("*.hpp", "*.h", "*.inc", "*.inl") for d in [*folders, HERE] for p in d.glob(e)]
    newest_header = max(p.stat().st_mtime for p in headers)
    for p in headers:
        text = p.read_text(encoding="utf-8")
        if p.parent != HERE and ARM_BLOCK.search(text):  # its copy is found before it, next to the copies of the sources
            copy = args.out / "gen" / p.parent.name / p.name
            copy.parent.mkdir(parents=True, exist_ok=True)
            copy.write_text(ARM_BLOCK.sub("", text), encoding="utf-8", newline="\n")

    def build(src: pathlib.Path):
        obj = args.out / (src.parent.name + "_" + src.stem + ".o")
        if obj.exists() and obj.stat().st_mtime > max(src.stat().st_mtime, newest_header, own.stat().st_mtime):
            return obj, ""
        text = src.read_text(encoding="utf-8")
        if src.parent != HERE:
            text = ARM_BLOCK.sub("", text)
            text = ARM_CACHE.sub("(void)0;", text)
        copy = args.out / "gen" / src.parent.name / src.name
        copy.parent.mkdir(parents=True, exist_ok=True)
        copy.write_text(f'#line 1 "{src.as_posix()}"\n' + text, encoding="utf-8", newline="\n")
        r = subprocess.run([str(cxx), *flags, "-iquote", str(src.parent), "-c", str(copy), "-o", str(obj)],
                           capture_output=True, text=True, errors="replace")
        return obj, r.stderr if r.returncode else ""

    with cf.ThreadPoolExecutor(8) as pool:
        built = list(pool.map(build, sources))
    failed = [e for _, e in built if e]
    if failed:
        print("\n".join(e[:3000] for e in failed))
        print("FAILED: the bench does not compile")
        return 1
    program = args.out / "swift_bench"
    r = subprocess.run([str(cxx), "--target=x86_64-linux-android34", "-static", "-o", str(program),
                        *[str(o) for o, _ in built], "-lz", "-Wl,--warn-unresolved-symbols"],
                       capture_output=True, text=True, errors="replace")
    missing = sorted({line.split("undefined symbol: ")[1] for line in r.stderr.splitlines() if "undefined symbol: " in line})
    (args.out / "not_in_the_bench.txt").write_text("\n".join(missing), encoding="utf-8")
    if r.returncode:
        print(r.stderr[-3000:])
        print("FAILED: the bench does not link")
        return 1
    if args.build_only:
        return 0
    if args.program:
        return subprocess.run(["wsl", "-e", wsl(program), wsl(args.lib), "program", *args.program]).returncode
    unknown = [c for c in args.cases if c not in CASES and c not in PROGRAMS]
    if unknown:
        sys.exit("no such case: " + ", ".join(unknown))
    if NEEDS_FOUNDATION & set(args.cases):
        args.foundation = True
    wanted = [p for p in PROGRAMS if p in args.cases or not args.cases]
    if not args.foundation and not args.arm64:
        wanted = [p for p in wanted if p not in NEEDS_FOUNDATION]
    wanted = [p for p in wanted if p not in NOT_YET or p in args.cases]
    have = (args.toolchain / "usr/bin/swift-frontend").exists()
    if (wanted or args.app) and not have:
        print(f"no Swift compiler in {args.toolchain}: the programs are left out")
        wanted, args.app = [], False
    tools = Toolchain(program, args.lib, args.toolchain, args.out.parent, "arm64" if args.arm64 else "x86_64")
    if wanted or args.app:
        for lib in sorted({x for p in PROGRAMS for x in PROGRAMS[p][1] if args.app or p in wanted}):
            if error := tools.build(lib, library=True):
                print("FAILED  " + error)
                return 1
        with cf.ThreadPoolExecutor(4) as pool:
            errors = [e for e in pool.map(lambda p: tools.build(p, *PROGRAMS[p]), wanted) if e]
        if errors:
            print("FAILED  " + "\n".join(errors))
            return 1
    if args.app:
        if error := make_app(tools, tools.out):
            print("FAILED  " + error)
            return 1
        print(f"made {tools.out / 'SwiftTest.app'}")
    if args.arm64:
        print(f"built for arm64: {', '.join(wanted)}")
        return 0
    bad = 0
    # A phone that has slept: its clock that counts the sleep is 31 hours ahead of the one that does not. On a PC they are
    # the same, and a deadline of the one read on the other goes unseen (the first run on a phone, 2026-12-26).
    slept = ["unshare", "-r", "-T", "--boottime", "111518", "--fork"]
    if subprocess.run(["wsl", "-e", *slept, "true"], capture_output=True).returncode:
        print("no time namespaces here: run as on a computer that never slept")
        slept = []
    cases = [c for c in CASES if c in args.cases or (not args.cases and (args.foundation or c not in NEEDS_FOUNDATION))] + wanted

    def run(case):
        what = ["program", wsl(tools.out) + "/" + case] if case in PROGRAMS else [case]
        with_foundation = ["env", "BENCH_FOUNDATION=1"] if args.foundation else []
        return subprocess.run(["wsl", "-e", *slept, *with_foundation, wsl(program), wsl(args.lib), *what], capture_output=True, text=True,
                              encoding="utf-8", errors="replace", timeout=120)

    with cf.ThreadPoolExecutor(4) as pool:
        results = list(pool.map(run, cases))
    for case, r in zip(cases, results):
        lines = r.stdout.splitlines()
        ok = r.returncode == 0 and not any(x.startswith("FAIL") for x in lines)
        ok = ok and (case not in PROGRAMS or "all passed" in lines)
        print(f"{'passed' if ok else 'FAILED'}  {case}: {sum(x.startswith('ok') for x in lines)} checks")
        if not ok or len(cases) == 1:
            print(r.stdout[-6000:])
            print(quiet(r.stderr)[-6000:])
        bad += not ok
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())