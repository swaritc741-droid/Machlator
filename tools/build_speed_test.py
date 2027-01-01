"""The speed test of runtime/x86/speed as programs: for Intel Macs, which the launcher runs (its page of Intel games;
android-app/src/main/assets/speed), for Apple silicon, and for Windows, to be started in Winlator, GameHub and the like
on the same phone.

    python tools/build_speed_test.py [--assets] [--out DIR] [--run]

--assets  writes the program for Intel Macs into the APK's assets (it is committed: a build does not make it)
--run     runs both Mac programs under qemu on the bench of run_runtime_test.py: the ratio there is one of qemu's work,
          not of a processor's time, but the sums must be the same
"""
import argparse
import os
import pathlib
import re
import shutil
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent
SOURCES = ROOT / "runtime" / "x86" / "speed"
sys.path.insert(0, str(ROOT / "tests" / "test_x86"))
from run_core_test import NDK, wsl  # noqa: E402

FLAGS = ["-O2", "-std=gnu11", "-w", "-ffp-contract=off", "-fno-math-errno", "-fno-stack-protector", "-nostdinc"]


def run(cmd):
    r = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, encoding="utf-8", errors="replace")
    if r.returncode:
        sys.exit(f"{' '.join(str(c) for c in cmd[:3])}...\n{r.stdout[-2000:]}{r.stderr[-3000:]}")


def tool(out: pathlib.Path, name: str, of: str = "ld.lld.exe") -> pathlib.Path:
    """The NDK's lld (and its llvm-ar) is several programs in one: its name says which."""
    exe = out / name
    if not exe.exists():
        for dll in NDK.glob("lib[wx]*.dll"):
            shutil.copyfile(dll, out / dll.name)
        shutil.copyfile(NDK / of, exe)
    return exe


def build(out: pathlib.Path) -> dict:
    out.mkdir(parents=True, exist_ok=True)
    made = {}
    for name, arch, version in (("speed_arm", "arm64", "11.0"), ("speed_intel", "x86_64", "10.13")):
        obj = out / f"{name}.o"
        run([NDK / "clang.exe", f"--target={arch}-apple-macos{version}", *FLAGS, "-c", SOURCES / "side_mac.c", "-o", obj])
        made[name] = out / name
        run([tool(out, "ld64.lld.exe"), "-arch", arch, "-platform_version", "macos", version, version, "-undefined",
             "dynamic_lookup", "-no_fixup_chains", "-dead_strip", "-x", "-o", made[name], obj])
    names = re.findall(r"^IMPORT .*?(\w+)\(", (SOURCES / "side_windows.c").read_text(), re.M)
    libs = []
    for dll, has in (("kernel32", [n for n in names if n[0].isupper() and n != "MessageBoxA"]), ("user32", ["MessageBoxA"]),
                     ("msvcrt", [n for n in names if n[0].islower()])):
        (out / f"{dll}.def").write_text(f"LIBRARY {dll}.dll\nEXPORTS\n" + "".join(f"  {n}\n" for n in has))
        libs.append(out / f"{dll}.lib")
        run([tool(out, "llvm-dlltool.exe", "llvm-ar.exe"), "-m", "i386:x86-64", "-d", out / f"{dll}.def", "-l", libs[-1]])
    obj = out / "speed_windows.obj"
    run([NDK / "clang.exe", "--target=x86_64-pc-windows-msvc", *FLAGS, "-c", SOURCES / "side_windows.c", "-o", obj])
    made["speed_windows"] = out / "speed_windows.exe"
    run([tool(out, "lld-link.exe"), "/nologo", "/entry:start", "/subsystem:windows", "/nodefaultlib", "/machine:x64",
         f"/out:{made['speed_windows']}", obj, *libs])
    return made


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--assets", action="store_true")
    ap.add_argument("--run", action="store_true")
    work = pathlib.Path(os.environ.get("X86_TEST_OUT", str(ROOT / "work" / "test_x86")))
    ap.add_argument("--out", type=pathlib.Path, default=work / "speed")
    args = ap.parse_args()
    made = build(args.out)
    print(", ".join(f"{name} {path.stat().st_size} bytes" for name, path in made.items()))
    if args.assets:
        to = ROOT / "android-app" / "src" / "main" / "assets" / "speed"
        to.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(made["speed_intel"], to / "speed_intel")
    if not args.run:
        return 0
    from run_runtime_test import build_bench, start  # noqa: E402
    exe = build_bench(args.out.parent)
    rows, bad = {}, 0
    for i, name in enumerate(("speed_arm", "speed_intel")):
        r = start(exe, wsl(made[name]), [])
        for line in r.stdout.splitlines():
            m = re.match(r"(.{22}) +([\d.]+) ns +(\w+)", line)
            if m:
                rows.setdefault(m[1].strip(), {})[i] = (float(m[2]), m[3])
        if r.returncode:
            print(r.stdout[-1500:], r.stderr[-2500:], f"{name}: exit {r.returncode}")
            bad = 1
    for name, row in rows.items():
        if len(row) == 2:
            same = row[0][1] == row[1][1]
            print(f"{name:24} {row[0][0]:9.3f} {row[1][0]:9.3f} ns {100 * row[0][0] / (row[1][0] or 1):5.0f} %"
                  f"{'' if same else '   THE SUMS DIFFER ' + row[0][1] + ' ' + row[1][1]}")
            bad |= not same
        else:
            bad = 1
    return 1 if bad or not rows else 0


if __name__ == "__main__":
    sys.exit(main())
