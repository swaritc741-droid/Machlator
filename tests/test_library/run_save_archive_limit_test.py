#!/usr/bin/env python3
"""excluded save-archive entries still count toward the archive's unpacked-size cap.

Compiles the Android-free SaveArchive.kt with tests/test_library/SaveArchiveLimitTest.kt and runs it on this
machine's JVM. The archive is generated as bytes; nothing is written but the test's empty staging folder.

Usage: python tests/test_library/run_save_archive_limit_test.py
Outputs go to work/test_save_archive_limit/ (ignored by git).
"""
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402
import host_load  # noqa: E402

WORK = ROOT / "work" / "test_save_archive_limit"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
SOURCES = [KT / "SaveArchive.kt", Path(__file__).resolve().parent / "SaveArchiveLimitTest.kt"]


def main() -> int:
    host_load.be_gentle()
    tc = toolchain.find()
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    jar = WORK / "save_archive_limit_test.jar"
    cmd = [str(tc.kotlinc), "-jvm-target", "17", "-nowarn", "-d", str(jar), *[str(s) for s in SOURCES]]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=tc.env())
    java = Path(tc.env()["JAVA_HOME"]) / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    cp = f"{jar}{';' if sys.platform == 'win32' else ':'}{tc.kotlin_stdlib}"
    run = [str(java), "-cp", cp, "SaveArchiveLimitTestKt", str(WORK / "staging")]
    print(">>", " ".join(run), flush=True)
    return subprocess.run(run).returncode


if __name__ == "__main__":
    sys.exit(main())
