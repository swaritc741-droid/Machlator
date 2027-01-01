#!/usr/bin/env python3
"""A Mac program's locales (runtime/darwin/guest_locale.cpp), its blank blocks (freed_memory.cpp), its code sets and its XML
(charset.cpp, xml_reader.cpp), built and run in WSL:
with glibc, and with Android's C library (a static x86_64 program) when an NDK for Linux is there. The two differ in what these
files work around, so one of them does not stand for the other.

    python tests/test_darwin/run_locale_and_blocks_test.py

The NDK is looked for as $HOME/android-ndk-*; without one that half is skipped, and the last line says so.
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
TESTS = (("guest_locale_test", ("guest_locale",)), ("freed_memory_test", ("freed_memory",)),
         ("charset_and_xml_test", ("charset", "xml_reader")))


def shell_path(p: Path) -> str:
    if sys.platform != "win32":
        return str(p)
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    root = shell_path(ROOT)
    flags = f"-std=c++20 -O1 -Wall -Wextra -Wno-deprecated-declarations -I{root}/runtime"
    lines = ["set -e", "d=$(mktemp -d)", "trap 'rm -rf $d' EXIT",
             # A German locale for the one test that wants a decimal comma, where the system has the sources of it.
             "mkdir $d/locales && (localedef -i de_DE -f UTF-8 $d/locales/de_DE.UTF-8 2>/dev/null || true)",
             "ndk=$(ls -d $HOME/android-ndk-*/toolchains/llvm/prebuilt/linux-x86_64/bin 2>/dev/null | tail -1)"]
    for test, sources in TESTS:
        files = " ".join([f"{root}/tests/test_darwin/{test}.cpp"] + [f"{root}/runtime/darwin/{s}.cpp" for s in sources])
        lines += [f"g++ {flags} {files} -o $d/{test} -pthread", f"echo '== {test}, glibc'",
                  f"$d/{test}",
                  f"if [ {test} = guest_locale_test -a -d $d/locales/de_DE.UTF-8 ]; then LOCPATH=$d/locales $d/{test}; fi",
                  "if [ -n \"$ndk\" ]; then",
                  f"  $ndk/x86_64-linux-android31-clang++ {flags} -static {files} -o $d/{test}_android",
                  f"  echo '== {test}, Android'", f"  $d/{test}_android", "fi"]
    lines += ["if [ -z \"$ndk\" ]; then echo 'no NDK for Linux here: run with glibc only'; fi"]
    script = "\n".join(lines)
    shell = ["wsl", "-e", "bash", "-c"] if sys.platform == "win32" else ["bash", "-c"]
    return subprocess.run([*shell, script]).returncode


if __name__ == "__main__":
    sys.exit(main())