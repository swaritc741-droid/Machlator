#!/usr/bin/env python3
"""PC test of the download card's controls (DownloadControl.kt), Steam's download regions (SteamRegions.kt), the Steam
client package for games (SteamRuntimePackage.kt), which games the stores' lists show (StoreListing.kt) and where a game's
HTTP request goes on to (HttpRedirect.kt).

Compiles these Android-free sources with tests/test_library/StoreLogicTest.kt and runs them on this machine's JVM.
No file of Valve's or of any game is read: the manifest and appinfo samples are in the test. Run after any change of
those files.

Usage: python tests/test_library/run_store_logic_test.py
Outputs go to work/test_store_logic/ (ignored by git).
"""
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402
import host_load  # noqa: E402

WORK = ROOT / "work" / "test_store_logic"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
SOURCES = [KT / "DownloadControl.kt", KT / "SteamRegions.kt", KT / "SteamRuntimePackage.kt", KT / "TlsNames.kt", KT / "HttpRedirect.kt", KT / "StoreListing.kt",
           KT / "MacBundle.kt", KT / "Plist.kt", KT / "LaunchScript.kt",
           Path(__file__).resolve().parent / "StoreLogicTest.kt"]


def main() -> int:
    host_load.be_gentle()
    tc = toolchain.find()
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    jar = WORK / "store_logic_test.jar"
    cmd = [str(tc.kotlinc), "-jvm-target", "17", "-nowarn", "-d", str(jar), *[str(s) for s in SOURCES]]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=tc.env())
    java = Path(tc.env()["JAVA_HOME"]) / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    run = [str(java), "-cp", f"{jar}{';' if sys.platform == 'win32' else ':'}{tc.kotlin_stdlib}", "StoreLogicTestKt",
           str(WORK / "files")]
    print(">>", " ".join(run), flush=True)
    return subprocess.run(run).returncode


if __name__ == "__main__":
    sys.exit(main())
