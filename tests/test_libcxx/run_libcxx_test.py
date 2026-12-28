#!/usr/bin/env python3
"""Runs the libc++ bridge (runtime/darwin/libcxx_bridge.cpp, libcxx_wide.cpp) on this PC, through WSL: no phone or game.

The runtime half is a static x86_64 Android executable, so it is the NDK's libc++ that answers. The other half stands for a
game: C++ compiled against libc++ headers set up as Apple's are - namespace __1, the alternate string layout, Darwin's
128-byte mbstate_t and 32-bit ctype bits - whose imports are bound through the bridge's own table.

Arguments: files with Mach-O import names, one a line (for example the UNRESOLVED names of a game's log). A name without
an address in the table fails the test.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "libcxx_test"

sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

TARGET = "--target=x86_64-linux-android34"
DARWIN_MASKS = """typedef unsigned int mask;
    static const mask space  = 0x4000;
    static const mask print  = 0x40000;
    static const mask cntrl  = 0x200;
    static const mask upper  = 0x8000;
    static const mask lower  = 0x1000;
    static const mask alpha  = 0x100;
    static const mask digit  = 0x400;
    static const mask punct  = 0x2000;
    static const mask xdigit = 0x10000;
    static const mask blank  = 0x20000;
    static const mask __regex_word = 0x80;
"""
# Runtime functions the test never reaches, but the bridge refers to.
NOT_NEEDED = """darwin_backtrace_symbols darwin_pthread_cond_broadcast darwin_pthread_cond_destroy darwin_pthread_cond_signal
darwin_pthread_cond_timedwait darwin_pthread_cond_wait darwin_pthread_detach_handle darwin_pthread_join_handle
darwin_pthread_mutex_destroy darwin_pthread_mutex_init darwin_pthread_mutex_lock darwin_pthread_mutex_trylock
darwin_pthread_mutex_unlock darwin_pthread_mutexattr_destroy darwin_pthread_mutexattr_init
darwin_pthread_mutexattr_settype darwin_sysconf""".split()


def run(cmd: list) -> None:
    subprocess.run([str(c) for c in cmd], check=True)


def wsl_path(p: Path) -> str:
    s = str(p.resolve())
    return f"/mnt/{s[0].lower()}/" + s[3:].replace("\\", "/") if s[1] == ":" else s


def apple_headers(include: Path, out: Path) -> None:
    """The headers that make the NDK's libc++ look like Apple's, put in front of the real ones."""
    out.mkdir(parents=True)
    site = (include / "__config_site").read_text()
    site, n = re.subn(r"#define _LIBCPP_ABI_NAMESPACE \S+", "#define _LIBCPP_ABI_NAMESPACE __1", site)
    assert n == 1, "the NDK's __config_site has no namespace line"
    (out / "__config_site").write_text(site + "\n#define _LIBCPP_ABI_ALTERNATE_STRING_LAYOUT\n")
    locale = (include / "__locale").read_text()
    locale, n = re.subn(r"#if defined\(_LIBCPP_PROVIDES_DEFAULT_RUNE_TABLE\)\n.*?#elif defined\(__GLIBC__\)",
                        lambda _: "#if 1\n" + DARWIN_MASKS + "#elif defined(__GLIBC__)", locale, count=1, flags=re.S)
    assert n == 1, "the NDK's __locale has no rune table block"
    (out / "__locale").write_text(locale)
    (out / "bits").mkdir()
    (out / "bits" / "mbstate_t.h").write_text(
        "#pragma once\n#include <sys/cdefs.h>\n"
        "typedef struct __mbstate_t { __attribute__((aligned(8))) char bytes[128]; } mbstate_t;\n")


def main() -> int:
    tc = toolchain.find()
    clang = tc.ndk_tool("clang++")
    include = tc.ndk_bin.parent / "sysroot" / "usr" / "include" / "c++" / "v1"
    if WORK.exists():
        shutil.rmtree(WORK)
    apple_headers(include, WORK / "apple")

    guest = WORK / "guest.so"
    run([clang, TARGET, "-std=c++20", "-O1", "-g0", "-fPIC", "-fno-threadsafe-statics", "-Wno-deprecated-declarations",
         "-isystem", WORK / "apple", "-c", TEST_DIR / "libcxx_guest.cpp", "-o", WORK / "guest.o"])
    run([clang, TARGET, "-shared", "-nostdlib", "-Wl,--hash-style=sysv,--eh-frame-hdr,-z,undefs", WORK / "guest.o", "-o",
         guest])

    undefined = subprocess.run([str(tc.ndk_tool("llvm-nm")), "-D", "-u", "--format=just-symbols", str(guest)],
                               check=True, capture_output=True, text=True).stdout.split()
    libc = [n.split("@")[0] for n in undefined if not n.startswith("_Z") and not n.startswith("__cxa")
            and n not in ("__gxx_personality_v0", "_Unwind_Resume", "__dso_handle")]
    lines = ["#include <cstddef>", "struct LibcName { const char* name; const void* addr; };", 'extern "C" {',
             "void mlr_test_not_needed();"]
    lines += [f"extern const char sym_{i}[] __asm__(\"{n}\");" for i, n in enumerate(libc)]
    lines += [f"void {n}() {{ mlr_test_not_needed(); }}" for n in NOT_NEEDED]
    lines += ["}", "extern const LibcName kLibcNames[] = {"]
    lines += [f'    {{"{n}", sym_{i}}},' for i, n in enumerate(libc)]
    lines += ["};", "extern const size_t kLibcNameCount = sizeof(kLibcNames) / sizeof(kLibcNames[0]);"]
    (WORK / "libc_names.cpp").write_text("\n".join(lines) + "\n")

    host = WORK / "host"
    run([clang, TARGET, "-std=c++20", "-O1", "-g", "-static", "-fno-builtin", "-I", ROOT / "runtime",
         "-Wl,--unresolved-symbols=report-all",
         TEST_DIR / "libcxx_host.cpp", WORK / "libc_names.cpp",
         ROOT / "runtime" / "darwin" / "libcxx_bridge.cpp", ROOT / "runtime" / "darwin" / "libcxx_wide.cpp",
         ROOT / "runtime" / "darwin" / "guest_locale.cpp",
         ROOT / "runtime" / "loader" / "symbol_resolver.cpp", "-o", host])
    files = " ".join(f"'{wsl_path(Path(a))}'" for a in sys.argv[1:])
    script = (f"d=$(mktemp -d) && cp '{wsl_path(host)}' '{wsl_path(guest)}' $d/ && chmod +x $d/host && "
              f"$d/host $d/guest.so $d {files}; r=$?; rm -rf $d; exit $r")
    rc = subprocess.run(["wsl", "-e", "bash", "-c", script]).returncode
    print("libc++ bridge test:", "PASS" if rc == 0 else f"FAIL (exit code {rc})")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
