#!/usr/bin/env python3
"""SQLite as macOS's /usr/lib/libsqlite3.dylib (runtime/third_party/sqlite3, darwin_sqlite.cpp, darwin_sysctl_env.cpp).
Checks that dlopen knows the library's names, that the APK build makes libmlr_sqlite3.so and that the arm64 build of
darwin_sqlite.cpp has the entries for variadic calls, then runs a static x86_64 Android executable (SQLite and
darwin_sqlite.cpp) directly on Linux (or WSL). With a built APK library
(work/apk_build/lib/arm64-v8a/libmlr_sqlite3.so), also checks that it exports every function the runtime asks for."""

from __future__ import annotations

import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "sqlite_test"
SO = ROOT / "work" / "apk_build" / "lib" / "arm64-v8a" / "libmlr_sqlite3.so"
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402


def main() -> int:
    rt = ROOT / "runtime"
    env = (rt / "darwin" / "darwin_sysctl_env.cpp").read_text(encoding="utf-8")
    crt = (rt / "darwin" / "darwin_crt.cpp").read_text(encoding="utf-8")
    build = (ROOT / "tools" / "build_apk.py").read_text(encoding="utf-8")
    problems = []
    if '"libsqlite3.dylib"' not in env:
        problems.append("dlopen does not take libsqlite3.dylib for the runtime's (darwin_sysctl_env.cpp)")
    if 'dlopen("libmlr_sqlite3.so"' not in crt or "register_sqlite(" not in crt:
        problems.append("darwin_crt.cpp does not register libmlr_sqlite3.so")
    if "build_sqlite(" not in build:
        problems.append("tools/build_apk.py does not build libmlr_sqlite3.so")
    if problems:
        for p in problems:
            print("FAIL", p)
        return 1
    print("PASS libsqlite3.dylib is known to dlopen, registered by darwin_crt.cpp and built by build_apk.py")
    tc = toolchain.find()
    WORK.mkdir(parents=True, exist_ok=True)
    sq = rt / "third_party" / "sqlite3"
    config = sq / "mlr_sqlite_config.h"
    objs = []
    for src in (sq / "sqlite3.c", sq / "mlr_sqlite_glue.c"):
        obj = WORK / f"{src.stem}.o"
        objs.append(obj)
        if not obj.exists() or obj.stat().st_mtime < max(src.stat().st_mtime, config.stat().st_mtime):
            subprocess.run([str(c) for c in (tc.ndk_tool("clang"), "--target=x86_64-linux-android34", "-O1", "-w", "-c",
                                             "-include", config, src, "-o", obj)], check=True)
    source = rt / "darwin" / "darwin_sqlite.cpp"
    arm = WORK / "darwin_sqlite_arm64.o"
    if subprocess.run([str(c) for c in (tc.ndk_tool("clang++"), "--target=aarch64-linux-android34", "-std=c++20", "-O2",
                                        "-Wall", "-Werror", "-I", rt, "-c", source, "-o", arm)]).returncode != 0:
        print("FAIL arm64 build of darwin_sqlite.cpp")
        return 1
    syms = subprocess.run([str(tc.ndk_tool("llvm-nm")), "--defined-only", str(arm)], capture_output=True, text=True,
                          check=True).stdout
    entries = {f"mlr_darwin_sqlite_{n}" for n in ("mprintf", "snprintf", "str_appendf", "log", "config", "db_config",
                                                  "vtab_config")}
    lost = entries - set(re.findall(r"\sT\s(\w+)$", syms, re.M))
    if lost:
        print("FAIL no arm64 entry:", ", ".join(sorted(lost)))
        return 1
    print("PASS arm64 entries for the variadic functions")
    exe = WORK / "sqlite_test"
    r = subprocess.run([str(c) for c in (
        tc.ndk_tool("clang++"), "--target=x86_64-linux-android34", "-std=c++20", "-O1", "-g", "-w", "-static",
        "-Wl,--unresolved-symbols=ignore-all", "-I", rt, "-include", config,
        TEST_DIR / "sqlite_test.cpp", source, *objs, "-o", exe)])
    if r.returncode != 0:
        print("FAIL build")
        return 1
    with tempfile.TemporaryDirectory() as d:
        p = str(exe)
        cmd = [p, d] if sys.platform != "win32" else ["wsl", "-e", f"/mnt/{p[0].lower()}{p[2:]}".replace("\\", "/"), "/tmp"]
        rc = subprocess.run(cmd).returncode
    if rc == 0 and SO.is_file():
        names = re.findall(r"MLR_SQLITE_FN\((\w+)\)", (rt / "darwin" / "sqlite_exports.inc").read_text(encoding="utf-8"))
        names += re.findall(r'(?:take|sym)\((?:lib, )?"(\w+)"', source.read_text(encoding="utf-8"))
        nm = subprocess.run([str(tc.ndk_tool("llvm-nm")), "-D", "--defined-only", str(SO)], capture_output=True,
                            text=True, check=True).stdout
        exported = set(re.findall(r"\sT\s(\w+)$", nm, re.M))
        missing = [n for n in names if n not in exported]
        print(("FAIL" if missing else "PASS"), f"{SO.name} exports {len(names) - len(missing)} of {len(names)} needed "
              f"functions" + (f"; missing: {', '.join(missing[:10])}" if missing else ""))
        rc = 1 if missing else 0
    print("SQLite test:", "PASS" if rc == 0 else f"FAIL (exit code {rc})")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
