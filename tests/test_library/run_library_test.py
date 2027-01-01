#!/usr/bin/env python3
"""PC test of the launcher's game detection: Info.plist (XML and binary), .icns, Mach-O architecture, engine, store.

Compiles the launcher's Android-free sources (Plist.kt, MacBundle.kt, FolderGames.kt) with tests/test_library/LibraryTest.kt
and runs them on this machine's JVM over the real game bundles. The game folders are only read; a game that is not on
this machine is skipped with a note. None of the three games ships a binary Info.plist, so the binary form is made
here from each real XML one (Python's plistlib) and from a synthetic dictionary with every value type.

Usage: python tests/test_library/run_library_test.py
Outputs go to work/test_library/ (ignored by git).
"""
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

WORK = ROOT / "work" / "test_library"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
SOURCES = [KT / "Plist.kt", KT / "MacBundle.kt", KT / "LaunchScript.kt", KT / "FolderGames.kt", Path(__file__).resolve().parent / "LibraryTest.kt"]
# The bundles on the developer's machine (read-only). First existing path of each game is used.
GAMES = {
    "cp2077": [Path(r"F:\CP2077\Cyberpunk2077.app")],
    "lop": [Path(r"D:\Ports\Lies of P\Lies of P\Lies Of P.app")],
    "stray": [Path(r"D:\Ports\Stray\game\Stray.app")],
}


def write_plists(out: Path, games: dict[str, Path]) -> None:
    for key, app in games.items():
        raw = (app / "Contents" / "Info.plist").read_bytes()
        (out / f"{key}.xml.plist").write_bytes(raw)
        (out / f"{key}.bin.plist").write_bytes(plistlib.dumps(plistlib.loads(raw), fmt=plistlib.FMT_BINARY))
    if games:
        (out / "expect_real").write_text("real plists were written\n", encoding="utf-8")
    synthetic = {
        "ascii": "Stray-Mac-Shipping",
        "unicode": "Киберпанк 2077 — «Ultimate» ✓",
        "escaped": 'a < b & c > "d"',
        "int": 5814786,
        "negative": -42,
        "big": 1 << 40,
        "real": 15.5,
        "yes": True,
        "no": False,
        "long": "x" * 300,
        "array": ["arm64", "x86_64"],
        "nested": {"inner": {"leaf": "ok"}},
        "data": bytes([0, 1, 2, 255]),
        "many": {f"key{i:02d}": i for i in range(40)},
    }
    (out / "synthetic.xml.plist").write_bytes(plistlib.dumps(synthetic, fmt=plistlib.FMT_XML))
    (out / "synthetic.bin.plist").write_bytes(plistlib.dumps(synthetic, fmt=plistlib.FMT_BINARY))


def main() -> int:
    tc = toolchain.find()
    if WORK.exists():
        shutil.rmtree(WORK)
    plists = WORK / "plists"
    plists.mkdir(parents=True)
    games = {}
    for key, candidates in GAMES.items():
        app = next((p for p in candidates if (p / "Contents" / "Info.plist").is_file()), None)
        if app is None:
            print(f"-- {key}: not on this machine ({candidates[0]}), skipped")
        else:
            games[key] = app
    write_plists(plists, games)

    jar = WORK / "library_test.jar"
    cmd = [str(tc.kotlinc), "-jvm-target", "17", "-nowarn", "-d", str(jar), *[str(s) for s in SOURCES]]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=tc.env())
    java = Path(tc.env()["JAVA_HOME"]) / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    run = [str(java), "-cp", f"{jar}{';' if sys.platform == 'win32' else ':'}{tc.kotlin_stdlib}", "LibraryTestKt",
           str(plists), *[f"{k}={p}" for k, p in games.items()]]
    print(">>", " ".join(run), flush=True)
    return subprocess.run(run).returncode


if __name__ == "__main__":
    sys.exit(main())
