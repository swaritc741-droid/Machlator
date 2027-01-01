#!/usr/bin/env python3
"""oversized stored lengths of compressed DMG chunks are refused before allocation.

Compiles the Android-free reader sources with tests/test_dmg/DmgStoredLimitTest.kt and runs it on this machine's JVM.
The chunks are made by the test; no disk image is read.

Usage: python tests/test_dmg/run_dmg_stored_limit_test.py
Outputs go to work/test_dmg_stored_limit/ (ignored by git).
"""
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import steam_libs  # noqa: E402
import toolchain  # noqa: E402
import host_load  # noqa: E402

WORK = ROOT / "work" / "test_dmg_stored_limit"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
HERE = Path(__file__).resolve().parent
SOURCES = [KT / "Plist.kt", KT / "Lzfse.kt", KT / "Bzip2.kt", KT / "ImageSource.kt", KT / "DmgImage.kt", KT / "ApfsVolume.kt", KT / "ImageFs.kt",
           HERE / "DmgStoredLimitTest.kt"]


def main() -> int:
    host_load.be_gentle()
    tc = toolchain.find()
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    jar = WORK / "dmg_stored_limit_test.jar"
    xz_jar = steam_libs.one("xz")
    cmd = [str(tc.kotlinc), "-jvm-target", "17", "-nowarn", "-cp", str(xz_jar), "-d", str(jar), *[str(s) for s in SOURCES]]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=tc.env())
    java = Path(tc.env()["JAVA_HOME"]) / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    cp = f"{jar}{';' if sys.platform == 'win32' else ':'}{tc.kotlin_stdlib}{';' if sys.platform == 'win32' else ':'}{xz_jar}"
    run = [str(java), "-cp", cp, "DmgStoredLimitTestKt"]
    print(">>", " ".join(run), flush=True)
    return subprocess.run(run).returncode


if __name__ == "__main__":
    sys.exit(main())
