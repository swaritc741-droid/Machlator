#!/usr/bin/env python3
"""PC test of the in-game overlay's model: sections, restart marks, quick actions, its settings' keys, the swipe.

Compiles the overlay's Android-free sources (OverlayModel.kt: what the panel behind the gear holds and how it behaves,
as data; HudPlace.kt: where the HUD stands; HudItems.kt: what it says; HudPower.kt: its watts; GpuClock.kt: the GPU's clock; HudSettings.kt: one for all games; MtlfxUpscaler.kt and MetalFxProbe.kt: the choices of the game's MetalFX upscaler and when they are offered) with
tests/test_overlay/OverlayTest.kt and runs them on this machine's JVM. Run it after any change of those files. Whether the whole app still compiles is checked by tests/test_controls/run_controls_test.py --compile-app.

Usage: python tests/test_overlay/run_overlay_test.py
Outputs go to work/test_overlay/ (ignored by git).
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import host_load  # noqa: E402
import launcher_strings  # noqa: E402
import toolchain  # noqa: E402

WORK = ROOT / "work" / "test_overlay"
KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
SOURCES = [KT / "OverlayModel.kt", KT / "HudPlace.kt", KT / "HudItems.kt", KT / "HudPower.kt", KT / "GpuClock.kt", KT / "HudSettings.kt", KT / "SettingsFile.kt", KT / "MtlfxUpscaler.kt", KT / "MetalFxProbe.kt", KT / "GameProfiles.kt",
           Path(__file__).resolve().parent / "OverlayTest.kt"]


def main() -> int:
    host_load.be_gentle()
    tc = toolchain.find(java=True, kotlin=True)
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    jar = WORK / "overlay_test.jar"
    strings_kt = WORK / "R.kt"  # R.string, str() and the launcher's texts (res/values*/strings.xml)
    launcher_strings.test_kotlin(strings_kt)
    cmd = [str(tc.kotlinc), "-jvm-target", "17", "-nowarn", "-d", str(jar), *[str(s) for s in SOURCES + [strings_kt]]]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=tc.env())
    java = Path(tc.env()["JAVA_HOME"]) / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    run = [str(java), "-cp", f"{jar}{os.pathsep}{tc.kotlin_stdlib}", "com.K1rAQu.Machlator.OverlayTestKt"]
    print(">>", " ".join(run), flush=True)
    return subprocess.run(run).returncode


if __name__ == "__main__":
    sys.exit(main())
