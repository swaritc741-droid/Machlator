#!/usr/bin/env python3
"""one save import at a time per game.

Compiles the Android-free SaveImportGuard.kt with tests/test_library/ImportGuardTest.kt and runs it on this
machine's JVM; no Android pickers, dialogs or activities are involved.

Usage: python tests/test_library/run_import_guard_test.py
Outputs go to work/test_import_guard/ (ignored by git).
"""
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402
import host_load  # noqa: E402

WORK = ROOT / "work" / "test_import_guard"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
SOURCES = [KT / "SaveImportGuard.kt", Path(__file__).resolve().parent / "ImportGuardTest.kt"]


def main() -> int:
    host_load.be_gentle()
    tc = toolchain.find()
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    jar = WORK / "import_guard_test.jar"
    cmd = [str(tc.kotlinc), "-jvm-target", "17", "-nowarn", "-d", str(jar), *[str(s) for s in SOURCES]]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=tc.env())
    java = Path(tc.env()["JAVA_HOME"]) / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    cp = f"{jar}{';' if sys.platform == 'win32' else ':'}{tc.kotlin_stdlib}"
    run = [str(java), "-cp", cp, "ImportGuardTestKt"]
    print(">>", " ".join(run), flush=True)
    return subprocess.run(run).returncode


if __name__ == "__main__":
    sys.exit(main())
