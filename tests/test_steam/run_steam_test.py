#!/usr/bin/env python3
"""PC probe of the launcher's Steam session (SteamSession.kt, branch experimental/steam). Talks to the real Steam network.

Usage: python tests/test_steam/run_steam_test.py [app id ...]     anonymous: what Steam says about those apps
       python tests/test_steam/run_steam_test.py qr               sign in with a QR code, list the account's mac games
       python tests/test_steam/run_steam_test.py gog [id ...]     GOG without an account: Mac builds read and laid out
       python tests/test_steam/run_steam_test.py branches [id ...]  the branches of a game ("betas"), without a network;
                                                                  with ids also what Steam says of those
       python tests/test_steam/run_steam_test.py kill             a download whose process is killed, continued by another
       python tests/test_steam/run_steam_test.py download         the downloader on a free depot (about 120 MB), with a
                                                                  stop and damage in the middle

Needs the JavaSteam jars (tools/steam_libs.py fetches them, each checked against its SHA-256). Works in
work/test_steam; nothing of the account is written anywhere but the QR address in work/test_steam/qr.txt.
"""
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import steam_libs  # noqa: E402
import toolchain  # noqa: E402

KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
HERE = Path(__file__).resolve().parent
# Stray, Lies of P, Control, Cyberpunk 2077: the games this project has run or unpacked.
DEFAULT_APPS = ["1332010", "1627720", "870780", "1091500"]


def main() -> int:
    tc = toolchain.find()
    jars = steam_libs.for_pc()
    work = ROOT / "work" / "test_steam"
    work.mkdir(parents=True, exist_ok=True)
    jar = work / "steam_test.jar"
    sep = ";" if sys.platform == "win32" else ":"
    libs = sep.join(str(j) for j in jars)
    # The class path goes through an argument file: the compiler's .bat wrapper splits a command line at ";".
    argfile = work / "kotlinc.args"
    argfile.write_text('-classpath "' + libs.replace("\\", "\\\\") + '"\n', encoding="utf-8")
    cmd = [str(tc.kotlinc), "-jvm-target", "17", "-nowarn", f"@{argfile}", "-d", str(jar),
           str(KT / "SteamSession.kt"), str(KT / "SteamCm.kt"), str(KT / "Https.kt"), str(KT / "QrCode.kt"), str(KT / "SteamDownload.kt"), str(KT / "StoreDownload.kt"), str(KT / "FolderGames.kt"), str(KT / "StoreListing.kt"), str(KT / "StoragePaths.kt"), str(KT / "GogSession.kt"), str(HERE / "GogTest.kt"),
           *[str(KT / n) for n in ("Plist.kt", "MacBundle.kt", "LaunchScript.kt", "Lzfse.kt", "ImageSource.kt", "DmgImage.kt", "ApfsVolume.kt", "ImageFs.kt", "Bzip2.kt")],
           str(HERE / "SteamProbe.kt"), str(HERE / "QrTest.kt"), str(HERE / "SteamDownloadTest.kt"), str(HERE / "BranchTest.kt")]
    print(">> compiling SteamSession.kt and the probe", flush=True)
    subprocess.run(cmd, check=True, env=tc.env())
    java = Path(tc.env()["JAVA_HOME"]) / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    args = sys.argv[1:] or DEFAULT_APPS
    if args[0] == "download":
        folder = work / "download"
        if folder.exists():
            shutil.rmtree(folder)
        folder.mkdir()
        return subprocess.run([str(java), "-cp", f"{jar}{sep}{libs}", "SteamDownloadTestKt", str(folder)]).returncode
    if args[0] == "branches":
        return subprocess.run([str(java), "-cp", f"{jar}{sep}{libs}", "BranchTestKt", *args[1:]]).returncode
    if args[0] == "kill":
        return kill_test(java, f"{jar}{sep}{libs}", work / "kill")
    if args[0] == "gog":
        folder = work / "gog"
        if folder.exists():
            shutil.rmtree(folder)
        folder.mkdir()
        # Cyberpunk 2077, Hollow Knight, The Witcher: Enhanced Edition - public descriptions of their Mac builds.
        ids = args[1:] or ["1423049311", "1308320804", "1207658924"]
        # The heap of a phone's app (growth limit 256 MB): GOG's chunks of 20 MB must get by with it.
        return subprocess.run([str(java), "-Xmx256m", "-cp", f"{jar}{sep}{libs}", "GogTestKt", str(folder), *ids], cwd=ROOT).returncode
    if args[0] == "qr":
        args = ["qr", str(work / "qr.txt")]
    else:
        rc = qr_test(java, f"{jar}{sep}{libs}", work)
        if rc:
            return rc
    return subprocess.run([str(java), "-cp", f"{jar}{sep}{libs}", "SteamProbeKt", *args]).returncode


def kill_test(java: Path, classpath: str, folder: Path) -> int:
    """A download whose process is killed in the middle, continued by a new process; then the same without the journal."""
    import time
    if folder.exists():
        shutil.rmtree(folder)
    folder.mkdir()
    cmd = [str(java), "-cp", classpath, "SteamDownloadTestKt", str(folder)]
    journal = folder / "linux.journal" / "journal.txt"
    first = subprocess.Popen(cmd + ["phase1"])
    deadline = time.time() + 300
    while time.time() < deadline and first.poll() is None:
        if journal.is_file() and journal.read_text(encoding="utf-8", errors="replace").count("\nc\t") >= 20:
            break
        time.sleep(0.2)
    if first.poll() is not None:
        print("FAIL  the first process ended by itself before it could be killed")
        return 1
    first.kill()  # no chance to finish anything: the way a closed or killed app ends
    first.wait()
    kept = journal.read_text(encoding='utf-8', errors='replace').count('\nc\t')
    print(f'>> the first process was killed with {kept} chunks in its journal', flush=True)
    rc = subprocess.run(cmd + ["phase2"]).returncode
    if rc:
        return rc
    shutil.rmtree(folder / "linux.journal")
    return subprocess.run(cmd + ["phase3"]).returncode


def qr_test(java: Path, classpath: str, work: Path) -> int:
    """Draws codes with the launcher's encoder and reads them back with OpenCV's decoder (skipped without OpenCV)."""
    texts = ["https://s.team/q/1/1234567890123456789", "A", "Machlator " * 9, "x" * 106]
    if subprocess.run([str(java), "-cp", classpath, "QrTestKt", str(work), *texts]).returncode:
        return 1
    try:
        import cv2
    except ImportError:
        print("-- no OpenCV (cv2) in this Python: the codes were drawn but not read back")
        return 0
    bad = 0
    for n, text in enumerate(texts):
        got = cv2.QRCodeDetector().detectAndDecode(cv2.imread(str(work / f"qr{n}.pgm"), cv2.IMREAD_GRAYSCALE))[0]
        if got != text:
            bad += 1
            print(f"FAIL  qr{n}.pgm reads back as {got!r}, expected {text!r}")
    print("QR: OK, 4 codes read back" if not bad else f"QR: FAILED {bad} of 4")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
