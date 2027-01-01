#!/usr/bin/env python3
"""Builds the signed Machlator APK (Kotlin launcher + JNI + C++20 runtime).

The toolchain (JDK, Android SDK / NDK, Kotlin compiler) is found or downloaded by tools/toolchain.py; nothing else
is needed besides Python 3.9+. Every build gets a new versionCode and versionName (patch 0..99, minor 0..9, each
carrying into the next: the first APK is 0.1.0 with versionCode 1, after 0.1.99 comes 0.2.0, after 0.9.99 1.0.0), written back into AndroidManifest.xml and build.gradle.kts; never reuse or lower one.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import host_load  # noqa: E402
import launcher_strings  # noqa: E402
import steam_libs  # noqa: E402
import toolchain  # noqa: E402
from translator_id import mesh_translator_id, msl_translator_id, translator_id  # noqa: E402
import zink_libs  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
APP_DIR = ROOT / "android-app"
WORK = ROOT / "work" / "apk_build"
OUT_APK = ROOT / "work" / "Machlator.apk"
# The same build under the package name of an app that phone firmwares know and give full performance to (--ludashi,
# --pubg), installable next to the main one: tag -> (package, launcher label, suffix of its icons, output file). The
# launcher's own update looks for the same packages (AppRelease.VARIANTS): a release carries them as
# "Machlator-<version>-<tag>.apk".
VARIANTS = {
    "ludashi": ("com.ludashi.benchmark", "Machlator LD", "ld", ROOT / "work" / "Machlator-ludashi.apk"),
    "pubg": ("com.tencent.ig", "Machlator PG", "pg", ROOT / "work" / "Machlator-pubg.apk"),
}
# Object files and dependency lists survive between builds (WORK is wiped every time): only translation units whose
# source, headers or flags changed are compiled again.
OBJ_CACHE = ROOT / "work" / "obj_cache"
# Unstripped libraries of every build, for turning crash-log addresses into file:line:
#   llvm-addr2line -Cfie work/symbols/<version>/libmachlator.so 0x<offset from "libmachlator.so+0x...">
SYMBOLS_DIR = ROOT / "work" / "symbols"

TARGET = "--target=aarch64-linux-android34"
# CPU baseline of every native library (docs/runtime-audit.md, 3.8; android-app/CMakeLists.txt has the same flag). The
# NDK default is plain ARMv8.0, where each std::atomic read-modify-write / compare-exchange is a call into an outline
# helper (__aarch64_ldadd8_acq_rel, __aarch64_cas8_acq ...) that checks for LSE at run time. The game binary itself needs
# ARMv8.5, so every phone that can run it has LSE (v8.1) and RCpc (LDAPR): with them the compiler puts ldadd / cas /
# swp / ldapr inline. Covers C, C++ and the inline / top-level asm (same integrated assembler; it only accepts more).
# -fno-emulated-tls: real ELF thread-locals (Android 10+; minSdk is 31). The NDK's default is a call of
# __emutls_get_address for each access, and that one allocates with malloc.
ARCH_FLAGS = ["-march=armv8.2-a+lse+rcpc", "-fno-emulated-tls"]
CMAKE_LISTS = APP_DIR / "CMakeLists.txt"
RES_DIR = APP_DIR / "src" / "main" / "res"
# Licence texts shipped inside the APK (assets/licenses/): the APK carries GPL-3.0 code (libmlr_lsfg.so, libmlr_fsr4lite.so) and
# MIT / BSD / zlib / Apache-2.0 code whose notices must travel with the binary. (source in the repo, name in the APK)
LICENSE_FILES = [
    (ROOT / "LICENSE", "LICENSE.txt"),
    (ROOT / "THIRD_PARTY_NOTICES.md", "THIRD_PARTY_NOTICES.md"),
    (ROOT / "runtime" / "third_party" / "aarchx" / "LICENSE", "AArchX-LGPL-2.1.txt"),
    (ROOT / "runtime" / "x86" / "gnu_cxx" / "COPYING.RUNTIME", "GCC-RUNTIME-EXCEPTION-3.1.txt"),
    (ROOT / "runtime" / "third_party" / "lsfg" / "LICENSE", "GPL-3.0.txt"),
    (ROOT / "runtime" / "third_party" / "dxbc" / "LICENSE.md", "DXVK-zlib.txt"),
    (ROOT / "runtime" / "third_party" / "fsr3" / "LICENSE.txt", "AMD-FidelityFX-MIT.txt"),
    (ROOT / "runtime" / "third_party" / "fsr4lite" / "AMD-FidelityFX-SDK-MIT.txt", "AMD-FidelityFX-SDK-MIT.txt"),
]

# The calls of libmachlator.so that pass the heap check first (runtime/core/heap_guard.cpp, off unless the launcher's
# switch MACHLATOR_HEAP_GUARD=1 turns it on); the same list as in android-app/CMakeLists.txt.
HEAP_GUARD_WRAP = ("malloc", "calloc", "realloc", "free", "posix_memalign", "malloc_usable_size", "getline")

# Set by configure_toolchain() from tools/toolchain.py (found on this machine or downloaded into .deps/).
TC: toolchain.Toolchain
CLANGXX = LLVM_STRIP = KOTLINC = KOTLIN_STDLIB = AAPT2 = D8 = ZIPALIGN = APKSIGNER = ADB = KEYTOOL = PLATFORM_JAR = \
    Path()


def configure_toolchain(tc: toolchain.Toolchain) -> None:
    global TC, CLANGXX, LLVM_STRIP, KOTLINC, KOTLIN_STDLIB, AAPT2, D8, ZIPALIGN, APKSIGNER, ADB, KEYTOOL, PLATFORM_JAR
    TC = tc
    # The compiler binary itself with --target (not the aarch64-...-clang++.cmd wrapper): arguments reach it unchanged.
    CLANGXX = tc.ndk_tool("clang++")
    LLVM_STRIP = tc.ndk_tool("llvm-strip")
    KOTLINC = tc.kotlinc
    KOTLIN_STDLIB = tc.kotlin_stdlib
    AAPT2 = tc.aapt2
    D8 = tc.d8
    ZIPALIGN = tc.zipalign
    APKSIGNER = tc.apksigner
    ADB = tc.adb
    KEYTOOL = tc.keytool
    PLATFORM_JAR = tc.platform_jar


MANIFEST = APP_DIR / "src" / "main" / "AndroidManifest.xml"
GRADLE_KTS = APP_DIR / "build.gradle.kts"
# Owner's rule (2026-12-07): the patch number runs 0..99 and the minor 0..9, each carrying into the next one:
# 0.1.99 -> 0.2.0, 0.9.99 -> 1.0.0.
PATCHES_PER_MINOR = 100
MINORS_PER_MAJOR = 10


def version_name_for(code: int) -> str:
    """versionName of a versionCode: code 1 = 0.1.0, every build one patch step further (101 = 0.2.0, 901 = 1.0.0)."""
    t = (code - 1) + PATCHES_PER_MINOR  # steps from 0.0.0; the first APK was 0.1.0
    major, rest = divmod(t, PATCHES_PER_MINOR * MINORS_PER_MAJOR)
    minor, patch = divmod(rest, PATCHES_PER_MINOR)
    return f"{major}.{minor}.{patch}"


def run(cmd: list[str | Path], env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    if env is None and globals().get("TC") is not None:
        env = TC.env()  # JAVA_HOME for the .bat / shell wrappers of d8, apksigner and kotlinc
    if env is not None:
        env = dict(env)
        env.setdefault("JAVA_OPTS", host_load.JAVA_OPTS)  # kotlinc / d8 / apksigner: capped heap (host_load)
    str_cmd = [str(c) for c in cmd]
    host_load.wait_for_ram(Path(str_cmd[0]).name)
    print(">>", " ".join(str_cmd))
    return subprocess.run(str_cmd, check=True, env=env)


def next_version() -> tuple[int, str]:
    """Каждый собранный APK получает новый versionCode (источник истины — AndroidManifest.xml)."""
    text = MANIFEST.read_text(encoding="utf-8")
    m = re.search(r'android:versionCode="(\d+)"', text)
    if not m:
        raise SystemExit(f"versionCode not found in {MANIFEST}")
    code = int(m.group(1)) + 1
    return code, version_name_for(code)


def current_version() -> tuple[int, str]:
    """The version AndroidManifest.xml already has (a release build of a committed version: nothing is written back)."""
    text = MANIFEST.read_text(encoding="utf-8")
    code = re.search(r'android:versionCode="(\d+)"', text)
    name = re.search(r'android:versionName="([^"]*)"', text)
    if not code or not name:
        raise SystemExit(f"versionCode / versionName not found in {MANIFEST}")
    if name.group(1) != version_name_for(int(code.group(1))):
        raise SystemExit(f"{MANIFEST}: versionName {name.group(1)} is not the one of versionCode {code.group(1)}")
    return int(code.group(1)), name.group(1)


def store_version(code: int, name: str) -> None:
    """Записывает версию в манифест и build.gradle.kts только после успешной сборки."""
    replacements = [
        (MANIFEST, r'android:versionCode="\d+"', f'android:versionCode="{code}"'),
        (MANIFEST, r'android:versionName="[^"]*"', f'android:versionName="{name}"'),
        (GRADLE_KTS, r"versionCode = \d+", f"versionCode = {code}"),
        (GRADLE_KTS, r'versionName = "[^"]*"', f'versionName = "{name}"'),
    ]
    for path, pattern, repl in replacements:
        text = path.read_text(encoding="utf-8")
        new_text, n = re.subn(pattern, repl, text, count=1)
        if n != 1:
            raise SystemExit(f"pattern {pattern!r} not found in {path}")
        path.write_text(new_text, encoding="utf-8")


def cmake_sources(target: str, command: str = "add_library", keyword: str = "SHARED") -> list[Path]:
    """Sources of add_library(<target> SHARED ...) in android-app/CMakeLists.txt: the one list of what is built.

    With command="target_sources", keyword="PRIVATE": the sources target_sources(<target> PRIVATE ...) adds (the game
    profiles of the machlator library).
    """
    text = CMAKE_LISTS.read_text(encoding="utf-8")
    m = re.search(re.escape(command) + r"\(\s*" + re.escape(target) + r"\s+" + keyword + r"\b(.*?)\)", text, re.S)
    if not m:
        raise SystemExit(f"{command}({target} {keyword} ...) not found in {CMAKE_LISTS}")
    out: list[Path] = []
    for tok in re.findall(r'"([^"]+)"|(\S+)', m.group(1)):
        entry = tok[0] or tok[1]
        if entry.startswith("#"):
            continue
        if entry.startswith("${RUNTIME_DIR}/"):
            path = ROOT / "runtime" / entry[len("${RUNTIME_DIR}/"):]
        else:
            path = APP_DIR / entry
        if not path.is_file():
            raise SystemExit(f"{CMAKE_LISTS}: source of {target} not found: {path}")
        out.append(path)
    if not out:
        raise SystemExit(f"{CMAKE_LISTS}: {command}({target}) lists no sources")
    return out


def dep_files(dep_path: Path) -> list[Path] | None:
    """Prerequisites from a compiler -MMD file (None when it cannot be read: the unit is then rebuilt)."""
    try:
        text = dep_path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return None
    text = text.replace("\\\r\n", " ").replace("\\\n", " ")
    sep = text.find(": ")
    if sep < 0:
        return None
    deps = [d.replace("\\ ", " ") for d in re.split(r"(?<!\\)\s+", text[sep + 2:].strip()) if d]
    return [Path(d) for d in deps]


def compile_units(sources: list[Path], flags: list[str], per_file: dict[str, list[str]], tag: str) -> list[Path]:
    """Compiles what changed (source, any header it includes, or its command line), in parallel. Returns the objects."""
    obj_dir = OBJ_CACHE / tag
    obj_dir.mkdir(parents=True, exist_ok=True)
    jobs = []
    objs: list[Path] = []
    for src in sources:
        stem = f"{src.stem}_{hashlib.sha1(str(src).encode()).hexdigest()[:8]}"
        obj, dep, cmd_file = obj_dir / f"{stem}.o", obj_dir / f"{stem}.d", obj_dir / f"{stem}.cmd"
        cmd = [str(CLANGXX), TARGET, *flags, *per_file.get(src.name, []), "-c", str(src), "-o", str(obj),
               "-MMD", "-MF", str(dep)]
        objs.append(obj)
        fresh = obj.is_file() and cmd_file.is_file() and cmd_file.read_text(encoding="utf-8") == "\n".join(cmd)
        if fresh:
            deps = dep_files(dep)
            obj_time = obj.stat().st_mtime
            fresh = deps is not None and all(d.is_file() and d.stat().st_mtime <= obj_time for d in deps)
        if not fresh:
            jobs.append((src, cmd, cmd_file, obj))
    print(f">> {tag}: {len(sources) - len(jobs)} of {len(sources)} objects up to date, compiling {len(jobs)}")

    def compile_one(job):
        src, cmd, cmd_file, obj = job
        t0 = time.monotonic()
        if obj.exists():
            obj.unlink()
        host_load.wait_for_ram(f"compiling {src.name}", 1536)
        started = time.time()
        res = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
        if res.returncode == 0:
            os.utime(obj, (started, started))  # a header saved while this ran is newer than the object
            cmd_file.write_text("\n".join(cmd), encoding="utf-8")
        return src, res, time.monotonic() - t0

    failed = False
    with concurrent.futures.ThreadPoolExecutor(max_workers=host_load.worker_count()) as pool:
        for src, res, secs in pool.map(compile_one, jobs):
            print(f">> compiled {src.relative_to(ROOT)} ({secs:.0f} s)")
            output = (res.stdout + res.stderr).strip()
            if output:
                print(output)
            failed = failed or res.returncode != 0
    if failed:
        raise SystemExit("compilation failed")
    return objs


def link_and_strip(objs: list[Path], link_flags: list[str], name: str, version_name: str, out: Path) -> None:
    """Links work/symbols/<version>/<name> (with debug line tables) and writes the stripped copy to `out`."""
    sym_dir = SYMBOLS_DIR / version_name
    sym_dir.mkdir(parents=True, exist_ok=True)
    unstripped = sym_dir / name
    run([CLANGXX, TARGET, "-shared", *[str(o) for o in objs], *link_flags, "-o", unstripped])
    run([LLVM_STRIP, "--strip-unneeded", "-o", out, unstripped])
    print(f">> {name}: {out.stat().st_size} bytes in the APK, symbols in {unstripped}")


def build_aarchx(out: Path, version_name: str) -> None:
    """Compiles and links libocerz.so, the x86_64 guest translator (AArchX core, Android port).

    The sources are in runtime/third_party/aarchx/ (vendored, LGPL-2.1): the modules that translate and run
    x86_64 code, and mlr_{vm,mem,host}.c, which make them a part of this process (include/ocerz/mlr.h). What the
    standalone program needs besides is kept with them and left out here. The two .s files are Mach-O assembler
    syntax and are converted to ELF by the vendored tools/macho2elf.py.
    """
    folder = ROOT / "runtime" / "third_party" / "aarchx"
    base = [*ARCH_FLAGS, "-fPIC", "-w", "-DNDEBUG", "-gline-tables-only", "-fno-omit-frame-pointer",
            "-fno-emulated-tls", f"-I{folder / 'include'}"]
    standalone = {"vm", "mem", "loader", "stack", "blocks", "android_bridge", "android_dylib", "android_imports",
                  "android_objc", "android_run", "android_syscall"}
    sources = [p for p in sorted((folder / "src").glob("*.c")) if p.stem not in standalone]
    # CLANGXX is clang++: -x c is what makes it compile the C files as C
    objs = compile_units(sources, ["-x", "c", "-std=gnu11", "-O2", *base], {}, "aarchx")
    for name in ("leaf", "abicall"):
        elf = WORK / f"aarchx_{name}.s"
        run([sys.executable, str(folder / "tools" / "macho2elf.py"),
             str(folder / "src" / f"{name}.s"), str(elf)])
        obj = OBJ_CACHE / "aarchx" / f"{name}.o"
        obj.parent.mkdir(parents=True, exist_ok=True)
        run([str(CLANGXX), TARGET, *base, "-Wno-unused-command-line-argument", "-c", str(elf), "-o", str(obj)])
        objs.append(obj)
    # The build id: translated code kept on the phone (src/tcache.c) is only used by the build that made it
    link_and_strip(objs, ["-nostdlib++", "-ldl", "-llog", "-lm", "-Wl,--no-undefined", "-Wl,-z,max-page-size=16384",
                          "-Wl,--build-id=sha1"], "libocerz.so", version_name, out)


def build_lsfg(out: Path, version_name: str) -> None:
    """Compiles and links libmlr_lsfg.so from the add_library(mlr_lsfg ...) list of android-app/CMakeLists.txt."""
    third = ROOT / "runtime" / "third_party"
    dxbc_inc = [f"-I{third / 'dxbc' / 'include' / d}" for d in ("dxbc", "spirv", "util", "dxvk")]
    base = ["-std=c++17", "-O2", *ARCH_FLAGS, "-fPIC", "-fexceptions", "-frtti", "-fvisibility=hidden", "-w",
            "-DNDEBUG", "-gline-tables-only", "-fno-omit-frame-pointer"]
    sources = cmake_sources("mlr_lsfg")
    dxbc_src = [s for s in sources if (third / "dxbc") in s.parents]
    lsfg_src = [s for s in sources if s not in dxbc_src]
    objs = compile_units(dxbc_src, base + dxbc_inc, {}, "mlr_lsfg_dxbc")
    objs += compile_units(
        lsfg_src,
        base + dxbc_inc + [
            f"-I{third / 'lsfg'}",
            "-DVK_NO_PROTOTYPES=1",
            "-DVK_USE_PLATFORM_ANDROID_KHR",
            # The engine's __android_log_print lines go to the runtime's log (lsfg_log_redirect.h).
            "-include", str(third / "lsfg" / "lsfg_log_redirect.h"),
        ],
        {},
        "mlr_lsfg",
    )
    link_and_strip(objs, ["-static-libstdc++", "-llog", "-Wl,--no-undefined"], "libmlr_lsfg.so", version_name, out)


def build_fsr4lite(out: Path, version_name: str) -> None:
    """Compiles and links libmlr_fsr4lite.so from the add_library(mlr_fsr4lite ...) list of android-app/CMakeLists.txt."""
    folder = ROOT / "runtime" / "third_party" / "fsr4lite"
    # The data files are in the objects through .incbin, which the compiler's dependency list does not name: their hash
    # in the command line does.
    data = hashlib.sha256(b"".join(p.read_bytes() for p in sorted((folder / "data").iterdir()))).hexdigest()[:16]
    objs = compile_units(cmake_sources("mlr_fsr4lite"), [
        "-x", "c", "-std=gnu11", "-O2", *ARCH_FLAGS, "-fPIC", "-fvisibility=hidden", "-w", "-DNDEBUG",
        "-gline-tables-only", "-fno-omit-frame-pointer", f"-DMLR_FSR4LITE_DATA=0x{data}ULL", f"-I{folder}",
    ], {}, "mlr_fsr4lite")
    link_and_strip(objs, ["-nostdlib++", "-landroid", "-ldl", "-llog", "-lm", "-Wl,--no-undefined"], "libmlr_fsr4lite.so",
                   version_name, out)


def build_sqlite(out: Path, version_name: str) -> None:
    """Compiles and links libmlr_sqlite3.so from the add_library(mlr_sqlite3 ...) list of android-app/CMakeLists.txt."""
    folder = ROOT / "runtime" / "third_party" / "sqlite3"
    # Default visibility: the runtime finds the sqlite3_* functions with dlsym.
    objs = compile_units(cmake_sources("mlr_sqlite3"), [
        "-x", "c", "-std=gnu11", "-O2", *ARCH_FLAGS, "-fPIC", "-w", "-DNDEBUG", "-gline-tables-only",
        "-include", str(folder / "mlr_sqlite_config.h"),
    ], {}, "mlr_sqlite3")
    link_and_strip(objs, ["-nostdlib++", "-ldl", "-llog", "-lm", "-Wl,--no-undefined"], "libmlr_sqlite3.so", version_name,
                   out)


def manifest_package() -> str:
    m = re.search(r'<manifest[^>]*\spackage="([^"]+)"', MANIFEST.read_text(encoding="utf-8"), re.S)
    if not m:
        raise SystemExit(f"package not found in {MANIFEST}")
    return m.group(1)


# Files the Java libraries need at run time (META-INF/services/...), filled by main() before the APK is packed.
JAVA_RESOURCES: dict[str, bytes] = {}


def package_apk(tag: str, package: str, label: str | None, out_apk: Path, base_package: str, version_code: int,
                version_name: str, native_libs: list[Path], keystore: Path) -> None:
    """aapt2 link + dex + native libraries + zipalign + sign for one variant of the APK.

    A variant under another package name (VARIANTS) is the same code: aapt2 --rename-manifest-package changes the
    application id and keeps the class names (com.K1rAQu.Machlator.*, which the JNI symbols are named after) and the
    resources' package. Two installed apps cannot declare the same provider authority, so the manifest copy of such a variant
    gets "<package>.logs" and "<package>.saves" (LogFileProvider and SavesDocumentsProvider build the same strings
    from Context.packageName).
    """
    manifest = MANIFEST
    extra: list[str] = []
    if package != base_package:
        text = MANIFEST.read_text(encoding="utf-8")
        all_auth = re.findall(r'android:authorities="[^"]*"', text)
        text, n = re.subn(r'android:authorities="' + re.escape(base_package) + r'\.(logs|saves)"',
                          lambda m: f'android:authorities="{package}.{m.group(1)}"', text)
        if n != 2 or len(all_auth) != 2:
            raise SystemExit(f"expected the .logs and .saves android:authorities in {MANIFEST}, found {all_auth}")
        if label:
            text, n = re.subn(r'(<application\b[^>]*?android:label=")[^"]*(")', rf"\g<1>{label}\g<2>", text, count=1,
                              flags=re.S)
            if n != 1:
                raise SystemExit(f"android:label of <application> not found in {MANIFEST}")
        icon = VARIANTS[tag][2]
        text, n_icon = re.subn(r'android:icon="@mipmap/ic_launcher"', f'android:icon="@mipmap/ic_launcher_{icon}"', text)
        text, n_round = re.subn(r'android:roundIcon="@mipmap/ic_launcher_round"',
                                f'android:roundIcon="@mipmap/ic_launcher_{icon}_round"', text)
        if n_icon != 1 or n_round != 1:
            raise SystemExit(f"expected android:icon and android:roundIcon in {MANIFEST}")
        manifest = WORK / f"AndroidManifest.{tag}.xml"
        manifest.write_text(text, encoding="utf-8")
        extra = ["--rename-manifest-package", package]
    unaligned_apk = WORK / f"unaligned.{tag}.apk"
    aligned_apk = WORK / f"aligned.{tag}.apk"
    run([
        AAPT2,
        "link",
        "-I",
        str(PLATFORM_JAR),
        "--manifest",
        str(manifest),
        "--min-sdk-version",
        "31",
        "--target-sdk-version",
        "35",
        "--version-code",
        str(version_code),
        "--version-name",
        version_name,
        "--replace-version",
        # Launcher icon (res/) and the licence texts (assets/licenses/).
        "-R",
        str(WORK / "res.zip"),
        "--auto-add-overlay",
        "--stable-ids",
        str(WORK / "R.ids"),  # the ids R.kt was made with
        "-A",
        str(WORK / "assets"),
        *extra,
        "-o",
        str(unaligned_apk),
    ])
    with zipfile.ZipFile(unaligned_apk, "a", compression=zipfile.ZIP_DEFLATED) as zf:
        for dex_file in sorted((WORK / "dex").glob("*.dex")):
            zf.write(dex_file, dex_file.name)
        for name, data in sorted(JAVA_RESOURCES.items()):
            zf.writestr(name, data)
        for lib in native_libs:
            zf.write(lib, f"lib/arm64-v8a/{lib.name}")
    run([ZIPALIGN, "-f", "4", str(unaligned_apk), str(aligned_apk)])
    run([
        APKSIGNER,
        "sign",
        "--ks",
        str(keystore),
        "--ks-pass",
        "pass:android",
        "--key-pass",
        "pass:android",
        "--out",
        str(out_apk),
        str(aligned_apk),
    ])


def adb_device_state() -> tuple[str | None, str]:
    """(serial, state) of the first device adb lists; (None, reason) when there is none."""
    if not ADB.exists():
        return None, f"adb not found at {ADB}"
    try:
        out = subprocess.run([str(ADB), "devices"], capture_output=True, text=True, timeout=30).stdout
    except (OSError, subprocess.TimeoutExpired) as e:
        return None, f"adb devices failed: {e}"
    rows = [ln.split("\t") for ln in out.splitlines()[1:] if "\t" in ln]
    for serial, state in rows:
        if state.strip() == "device":
            return serial, "device"
    if rows:
        return None, f"{rows[0][0]} is '{rows[0][1].strip()}' (allow USB debugging on the phone)"
    return None, "no device connected"


def install_variants(variants: list[tuple[str, str, str | None, Path]], base_package: str, launch: str) -> None:
    """Installs every built APK on the connected phone; a missing phone is a note, not an error."""
    serial, state = adb_device_state()
    if serial is None:
        print(f"\nInstall skipped: {state}.")
        return
    for tag, package, _label, out_apk in variants:
        print(f"\n== Installing [{tag}] {package} on {serial} ==")
        run([ADB, "-s", serial, "install", "-r", str(out_apk)])
    tags = {tag: package for tag, package, _l, _o in variants}
    # "auto": the renamed build when one was built (it is the one the test run is for), else the main one.
    target = next((t for t in VARIANTS if t in tags), "main") if launch == "auto" else launch
    if target in tags:
        # The activity class keeps its original package under a renamed application id.
        run([ADB, "-s", serial, "shell", "am", "start", "-n", f"{tags[target]}/{base_package}.LibraryActivity"])


def main() -> int:
    sys.stdout.reconfigure(line_buffering=True)  # keep our lines in order with the tools' own output
    parser = argparse.ArgumentParser(description="Build the Machlator APK")
    parser.add_argument("--deps-only", action="store_true",
                        help="Only check the toolchain and download what is missing; build nothing")
    parser.add_argument("--zink-dir", type=Path, metavar="DIR",
                        help="take Mesa's Zink from this folder (the output of Machlator-Zink's scripts/build.sh) "
                             "instead of the release named in tools/zink_libs.py")
    parser.add_argument("--no-download", action="store_true",
                        help="Never download: fail with a hint when a tool is missing")
    parser.add_argument("--accept-licenses", action="store_true",
                        help="Answer 'y' to sdkmanager's Android SDK licence questions (only if you accept them)")
    parser.add_argument("--install", action="store_true",
                        help="Install the built APK(s) via adb when a phone is connected, then start the launcher")
    parser.add_argument("--launch", choices=["auto", "main", *VARIANTS, "none"], default="auto",
                        help="Which variant --install starts afterwards (auto: a renamed one when built, else main)")
    for tag, (package, label, _icon, _out) in VARIANTS.items():
        parser.add_argument(f"--{tag}", action="store_true",
                            help=f"Also build the same APK under the package name {package} (\"{label}\"): some vendor "
                                 "firmwares give full performance to packages they know")
    parser.add_argument("--clean", action="store_true", help="Drop the object cache: recompile every source")
    parser.add_argument("--keep-version", action="store_true",
                        help="Build the version AndroidManifest.xml already has and write nothing back (the release "
                             "workflow builds a committed version this way)")
    parser.add_argument("--core-only", action="store_true",
                        help="Check that the core builds without any game profile: compile and link the sources of "
                             "add_library(machlator ...) alone (no target_sources), then stop. No APK, no new version")
    parser.add_argument("--native-only", action="store_true",
                        help="Compile and link libmachlator.so (core and game profiles), then stop. No APK, no new version")
    parser.add_argument("--validation-layer", type=Path, metavar="SO",
                        help="DEBUG builds only: put this arm64 libVkLayer_khronos_validation.so (Khronos "
                             "Vulkan-ValidationLayers Android release, Apache-2.0) into the APK; the marker file "
                             "machlator_vk_validation turns it on. Never for a release.")
    args = parser.parse_args()
    host_load.be_gentle()  # below-normal priority, half the cores (MACHLATOR_FULL_SPEED=1 for all of them)

    if args.deps_only:
        toolchain.ensure(download_missing=not args.no_download, accept_licenses=args.accept_licenses)
        print("Toolchain complete.")
        return 0

    version_code, version_name = current_version() if args.keep_version else next_version()
    if args.core_only:
        version_name = "core-only"
        print("== Core-only check: libmachlator.so without game profiles (no APK, no new version) ==")
    elif args.native_only:
        version_name = "native-only"
        print("== Native-only build: libmachlator.so with game profiles (no APK, no new version) ==")
    else:
        # The version is the first line of every build log, and the runtime prints it first in every game log.
        print(f"== Building Machlator {version_name} (versionCode {version_code}) ==")
    # Before the long part of the build: a download that fails then costs nothing.
    if not args.native_only:
        zink = (zink_libs.from_folder(args.zink_dir) if args.zink_dir
                else zink_libs.for_apk(download=not args.no_download))
    configure_toolchain(toolchain.ensure(download_missing=not args.no_download, accept_licenses=args.accept_licenses))

    if WORK.exists():
        shutil.rmtree(WORK)
    if args.clean and OBJ_CACHE.exists():
        shutil.rmtree(OBJ_CACHE)
    (WORK / "dex").mkdir(parents=True)
    (WORK / "lib" / "arm64-v8a").mkdir(parents=True)
    (WORK / "assets" / "licenses").mkdir(parents=True)

    # 1. Build libmachlator.so (arm64-v8a). The source list is android-app/CMakeLists.txt (add_library(machlator ...)):
    # a file added there is built here too, so the two build descriptions cannot drift apart.
    common_flags = [
        "-std=c++20",
        "-O2",
        *ARCH_FLAGS,  # LSE atomics inline (see ARCH_FLAGS); libmlr_vkhook.so shares these flags
        "-Wall",
        "-Wextra",
        # Vulkan structures are written the usual way, VkFoo x{VK_STRUCTURE_TYPE_FOO}: the type first, every other
        # field zero. -Wextra reports each one (about 380), which buried the warnings worth reading.
        "-Wno-missing-field-initializers",
        "-fPIC",
        # Line tables only: enough for llvm-addr2line on a crash address, cheap to produce, stripped from the APK.
        "-gline-tables-only",
        # The crash handler and the frame-stall sampler walk frame-pointer chains.
        "-fno-omit-frame-pointer",
        # Lock discipline checked at build time (runtime/core/thread_annotations.hpp): accesses to variables marked
        # MLR_GUARDED_BY without their mutex are warnings. The define teaches the analysis libc++'s mutex types.
        "-Wthread-safety",
        "-D_LIBCPP_ENABLE_THREAD_SAFETY_ANNOTATIONS",
        # Release build, like libmlr_lsfg.so and CMake's Release type. The runtime itself has no assert(); this covers
        # headers that use one (checked 2026-11-28, docs/optimization-audit-7.md, 4.2).
        "-DNDEBUG",
        f"-I{ROOT / 'runtime'}",
    ]
    so_out = WORK / "lib" / "arm64-v8a" / "libmachlator.so"
    core_sources = cmake_sources("machlator")
    profile_sources = [] if args.core_only else cmake_sources("machlator", "target_sources", "PRIVATE")
    if profile_sources:
        # Engine modules and profiles register themselves: one left out of the list links without an error and is only missing.
        on_disk = [p for d in ("engines", "profiles") for p in (ROOT / "runtime" / d).rglob("*.cpp")]
        if forgotten := sorted({p.resolve() for p in on_disk} - {p.resolve() for p in profile_sources}):
            raise SystemExit(f"{CMAKE_LISTS}: not in target_sources(machlator ...): " + ", ".join(map(str, forgotten)))
    objs = compile_units(
        core_sources + profile_sources,
        common_flags + [
            # Nothing interposes the runtime's exported symbols (the guest binds through SymbolResolver), so calls
            # between them may be direct and inlined. No (Thin)LTO: the objc_msgSend asm references symbols by name.
            "-fno-semantic-interposition",
        ],
        # The version string changes with every build: only the file that prints it sees it, the rest stays cached.
        # The translator id (hash of the AIR -> SPIR-V sources) goes to metal_shaders.cpp only: a changed translator
        # empties the shader / pipeline cache by itself (0.1.78), no kShaderCacheVersion bump or "clear cache" needed.
        {"game_runner.cpp": [f"-DMLR_BUILD_VERSION_RAW={version_name}"],
         "metal_shaders.cpp": [f"-DMLR_TRANSLATOR_ID=0x{translator_id()}ULL",
                               f"-DMLR_MSL_TRANSLATOR_ID=0x{msl_translator_id()}ULL",
                               f"-DMLR_MESH_TRANSLATOR_ID=0x{mesh_translator_id()}ULL"]},
        "machlator",
    )
    link_and_strip(
        objs,
        [
            "-static-libstdc++",
            "-landroid",
            # No -lvulkan: Vulkan entry points come from a run-time chosen loader (vk_dispatch.hpp).
            "-ldl",
            "-laaudio",
            "-lmediandk",
            "-llog",
            # A source missing from the list must fail the link, not dlopen on the phone (0.1.26).
            "-Wl,--no-undefined",
            # The library's calls of its own exported functions go straight to them, not through a symbol search by name at
            # load and the PLT: no other library defines or replaces them.
            "-Wl,-Bsymbolic-functions",
            *[f"-Wl,--wrap={f}" for f in HEAP_GUARD_WRAP],
        ],
        "libmachlator.so",
        version_name,
        so_out,
    )
    if args.core_only:
        print(f"\nCore-only check passed: {len(core_sources)} core sources compile and link with -Wl,--no-undefined "
              f"and no game profile ({len(cmake_sources('machlator', 'target_sources', 'PRIVATE'))} profile sources left out).")
        return 0
    build_fsr4lite(WORK / "lib" / "arm64-v8a" / "libmlr_fsr4lite.so", version_name)
    build_sqlite(WORK / "lib" / "arm64-v8a" / "libmlr_sqlite3.so", version_name)
    if args.native_only:
        print(f"\nNative-only build passed: {len(core_sources)} core + {len(profile_sources)} profile sources.")
        return 0

    # (libmlr_fsr4lite.so, FSR 4 Lite, was built above: like 1c a library of its own, opened when the player chose it.)
    # 1b. libmlr_vkhook.so: custom Vulkan driver hook (vk_driver_hook.cpp). Linked -z global so that
    # the private libvulkan copy binds android_load_sphal_library / android_dlopen_ext to it; no libc++.
    hook_out = WORK / "lib" / "arm64-v8a" / "libmlr_vkhook.so"
    hook_objs = compile_units(
        cmake_sources("mlr_vkhook"),
        common_flags + [
            "-fno-exceptions",
            "-fno-rtti",
            # Only the explicitly visibility("default") hooks are exported into the -z global scope.
            "-fvisibility=hidden",
            "-fvisibility-inlines-hidden",
        ],
        {},
        "mlr_vkhook",
    )
    link_and_strip(
        hook_objs,
        ["-nostdlib++", "-ldl", "-llog", "-Wl,-z,global", "-Wl,--no-undefined"],
        "libmlr_vkhook.so",
        version_name,
        hook_out,
    )

    # 1c. libmlr_lsfg.so: LSFG frame generation (third-party engine + DXBC translator, see android-app/CMakeLists.txt).
    # A library of its own with its own C++ runtime; libmachlator.so opens it with dlopen when the player supplied a
    # Lossless.dll, so a build problem or a missing file here can never keep the game from starting.
    build_lsfg(WORK / "lib" / "arm64-v8a" / "libmlr_lsfg.so", version_name)

    # 1e. libocerz.so: the translator of x86_64 code (AArchX). A library of its own, opened with dlopen for an Intel
    # program only (runtime/x86/guest.cpp): it is LGPL, and nothing of it is in a process with an arm64 game.
    build_aarchx(WORK / "lib" / "arm64-v8a" / "libocerz.so", version_name)

    # 1d. libmlr_steamhost.so: the Steam host of the ":steam" process (android-app/src/main/cpp/steam_host/). It loads
    # Valve's libsteamclient.so, which the player downloads in the launcher; nothing of Valve's is in the APK.
    steam_objs = compile_units(cmake_sources("mlr_steamhost"), common_flags + ["-fvisibility=hidden"], {}, "mlr_steamhost")
    link_and_strip(steam_objs, ["-static-libstdc++", "-ldl", "-llog", "-Wl,--no-undefined"], "libmlr_steamhost.so",
                   version_name, WORK / "lib" / "arm64-v8a" / "libmlr_steamhost.so")

    # 2. Compile Kotlin sources into one jar (a jar, not loose .class files: their paths would overflow the Windows
    # command line of the d8 wrapper).
    kt_sources = sorted((APP_DIR / "src" / "main" / "kotlin").rglob("*.kt"))
    # The launcher's texts are Android string resources (res/values*/strings.xml): the resources are compiled first and
    # an aapt2 link pass gives their ids (R.txt), which tools/launcher_strings.py writes as R.kt for kotlinc. The links
    # of the APK variants take the same ids (--stable-ids R.ids).
    run([AAPT2, "compile", "--dir", str(RES_DIR), "-o", str(WORK / "res.zip")])
    run([AAPT2, "link", "-I", str(PLATFORM_JAR), "--manifest", str(MANIFEST), "--min-sdk-version", "31",
         "--target-sdk-version", "35", "-R", str(WORK / "res.zip"), "--auto-add-overlay",
         "--output-text-symbols", str(WORK / "R.txt"), "--emit-ids", str(WORK / "R.ids"), "-o", str(WORK / "r_ids.apk")])
    (WORK / "r_ids.apk").unlink(missing_ok=True)
    string_problems = launcher_strings.check(RES_DIR)
    if string_problems:
        raise SystemExit("launcher strings:\n  " + "\n  ".join(string_problems))
    r_count = launcher_strings.r_kotlin(WORK / "R.txt", WORK / "gen" / "R.kt")
    print(f"R.kt: {r_count} resource ids")
    kt_sources.append(WORK / "gen" / "R.kt")
    classes_jar = WORK / "classes.jar"
    # EXPERIMENTAL (branch experimental/steam): the Steam client's Java libraries (tools/steam_libs.py: pinned
    # versions, each file checked against its SHA-256). The class path goes through an argument file, because the
    # compiler's .bat wrapper splits a command line at ";".
    steam_jars = steam_libs.for_apk(download=not args.no_download)
    # The sources go through the same file: on Windows a command line of the .bat wrapper ends at 8191 characters, and
    # about a hundred source paths reach that as soon as the repository lies a few folders deep (0.2.92: the build
    # worked in D:\Ports\Machlator and failed in a longer path).
    kotlinc_args = WORK / "kotlinc.args"
    kotlinc_args.write_text(
        '-classpath "' + os.pathsep.join([str(PLATFORM_JAR), *map(str, steam_jars)]).replace("\\", "\\\\") + '"\n' +
        "".join('"' + str(k).replace("\\", "\\\\") + '"\n' for k in kt_sources),
        encoding="utf-8")
    run([
        KOTLINC,
        "-jvm-target",
        "17",
        f"@{kotlinc_args}",
        "-d",
        str(classes_jar),
    ])

    # 3. Dex classes + kotlin-stdlib
    run([
        D8,
        "--release",  # d8's default is a debug build; line numbers stay in both
        "--lib",
        str(PLATFORM_JAR),
        "--min-api",
        "31",
        "--output",
        str(WORK / "dex"),
        str(classes_jar),
        str(KOTLIN_STDLIB),
        *map(str, steam_jars),
    ])
    # What those libraries carry beside classes and need at run time: the service lists (which HTTP engine ktor
    # finds, the security provider). They go into the APK under their own names; their licence files go to assets (one flat folder: the launcher lists it).
    java_resources: dict[str, bytes] = {}
    for lib in steam_jars:
        with zipfile.ZipFile(lib) as zf:
            for info in zf.infolist():
                name = info.filename
                if name.startswith("META-INF/services/") and not info.is_dir() and info.file_size:
                    java_resources[name] = java_resources.get(name, b"") + zf.read(info).rstrip() + b"\n"
                elif re.fullmatch(r"(META-INF/)?(LICEN[SC]E|NOTICE)[^/]*", name, re.I):
                    (WORK / "assets" / "licenses" / f"Steam-{lib.stem}-{Path(name).stem}.txt").write_bytes(zf.read(info))
    (WORK / "assets" / "licenses" / "Steam-LIBRARIES.txt").write_text(steam_libs.NOTICE, encoding="utf-8")
    JAVA_RESOURCES.clear()
    JAVA_RESOURCES.update(java_resources)

    # 4. The licence texts that travel inside the APK (the resources were compiled before the Kotlin step).
    # The Kotlin standard library is dexed into the APK (Apache-2.0, sections 4(a) and 4(d)): its licence and NOTICE
    # come from the compiler distribution this build uses (kotlinc/license/), so they always match the stdlib.
    kotlin_licenses = [
        (TC.kotlin_home / "license" / "LICENSE.txt", "Kotlin-Apache-2.0.txt"),
        (TC.kotlin_home / "license" / "NOTICE.txt", "Kotlin-NOTICE.txt"),
    ]
    for src, name in LICENSE_FILES + kotlin_licenses:
        if not src.is_file():
            hint = (" (the Kotlin compiler in use has no license/ folder: point KOTLIN_HOME at an unpacked "
                    "kotlin-compiler zip from JetBrains)") if src.parent.name == "license" else ""
            raise SystemExit(f"licence file missing: {src}{hint}")
        shutil.copyfile(src, WORK / "assets" / "licenses" / name)
    # The launcher's own assets (android-app/src/main/assets/: the start picture). The list of Cyberpunk 2077 files the
    # launcher checked up to 0.3.26 (game_files.tsv) is gone: a copy left in the work folder by an older build is not packed.
    app_assets = APP_DIR / "src" / "main" / "assets"
    (WORK / "assets" / "game_files.tsv").unlink(missing_ok=True)
    shutil.copytree(app_assets, WORK / "assets", dirs_exist_ok=True)
    launcher_strings.write_tables(WORK / "assets" / "l10n")  # L10n.kt: where the system gives another language than asked for

    # 5. Link APK resources/manifest via aapt2, bundle dex & .so, zipalign & sign. One compiled set of classes and
    # libraries goes into every variant: the variants differ only in the manifest (package name, label, authority).
    if args.validation_layer:
        if args.validation_layer.name != "libVkLayer_khronos_validation.so" or not args.validation_layer.is_file():
            raise SystemExit(f"--validation-layer: not a libVkLayer_khronos_validation.so: {args.validation_layer}")
        shutil.copy2(args.validation_layer, WORK / "lib" / "arm64-v8a" / args.validation_layer.name)
        print(f"DEBUG APK: Vulkan validation layer inside ({args.validation_layer.stat().st_size >> 20} MiB)")
    # OpenGL games on Android: Mesa's Zink (OpenGL over the phone's Vulkan driver), from the release of
    # K1rAQu/Machlator-Zink that tools/zink_libs.py names, or from a folder of one's own (--zink-dir).
    for pattern in ("libEGL_mesa.so", "libgallium-*.so"):  # another version's, left from an earlier build
        for stale in (WORK / "lib" / "arm64-v8a").glob(pattern):
            stale.unlink()
    for so in zink[0]:
        shutil.copy2(so, WORK / "lib" / "arm64-v8a" / so.name)
    for lic in zink[1]:
        shutil.copyfile(lic, WORK / "assets" / "licenses" / lic.name)
    print(f"Zink inside: {args.zink_dir or zink_libs.TAG} ({', '.join(so.name for so in zink[0])}, "
          f"{sum(so.stat().st_size for so in zink[0]) >> 20} MiB)")
    for so in steam_libs.native_for_apk(download=not args.no_download):
        shutil.copy2(so, WORK / "lib" / "arm64-v8a" / so.name)
    native_libs = sorted((WORK / "lib" / "arm64-v8a").glob("*.so"))
    # MACHLATOR_KEYSTORE: a second checkout signs with the key of the first one, so its APK installs over the other's.
    keystore = Path(os.environ.get("MACHLATOR_KEYSTORE") or ROOT / "work" / "debug.keystore")
    if not keystore.exists():
        if os.environ.get("MACHLATOR_KEYSTORE"):
            sys.exit(f"MACHLATOR_KEYSTORE: {keystore} is missing")
        run([
            KEYTOOL,
            "-genkeypair",
            "-v",
            "-keystore",
            str(keystore),
            "-alias",
            "androiddebugkey",
            "-keyalg",
            "RSA",
            "-keysize",
            "2048",
            "-validity",
            "10000",
            "-storepass",
            "android",
            "-keypass",
            "android",
            "-dname",
            "CN=Machlator Debug,O=Machlator,C=US",
        ])

    OUT_APK.parent.mkdir(parents=True, exist_ok=True)
    base_package = manifest_package()
    # (tag, package, launcher label, output file)
    variants = [("main", base_package, None, OUT_APK)]
    variants += [(tag, package, label, out) for tag, (package, label, _icon, out) in VARIANTS.items()
                 if getattr(args, tag)]
    for tag, package, label, out_apk in variants:
        package_apk(tag, package, label, out_apk, base_package, version_code, version_name, native_libs, keystore)
    if not args.keep_version:
        store_version(version_code, version_name)
    print()
    for tag, package, _label, out_apk in variants:
        print(f"Built signed APK [{tag}]: {out_apk} ({out_apk.stat().st_size} bytes), package {package}, "
              f"version {version_name} (versionCode {version_code})")

    if args.install:
        install_variants(variants, base_package, args.launch)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
