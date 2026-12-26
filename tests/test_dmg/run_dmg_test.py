#!/usr/bin/env python3
"""PC tests of the launcher's disk image installer: DmgImage.kt (UDIF, HFS+), ApfsVolume.kt, Lzfse.kt, ImageFs.kt
(the file-system layer and links inside a bundle) and DmgInstaller.kt.

Compiles those Android-free sources with the tests of this folder and runs them on this machine's JVM. Real images
and games on the developer's machine are only read; what a test changes is a copy it makes under work/ (ignored by
git). A test whose data is not on this machine is skipped with a note.

Usage: python tests/test_dmg/run_dmg_test.py [mode]
  (no mode)             links, the LZFSE decoder, and the reader on the reference image (windows of each file)
  --full                the same, the reader comparing every byte and the partition checksum (minutes)
  --install             the same, then the installer in its consuming mode on a copy of the reference image,
                        stopped three ways and continued; the result compared with the unpacked game, every byte
  --links-only          only the links test (no image needed)
  --lzfse-only          only the LZFSE decoder on real LZFSE streams
  --lzma-only           only LZMA- and bzip2-packed images made by udif_images.py (no image needed)
  --keep-only [IMAGE]   only the installer with the image kept, on a made-up image and on IMAGE (only read; needs room
                        for its game under work/, which is deleted afterwards)
  --update-only [OLD NEW]
                        only the installer over an installed version: on a made-up image, and from the image OLD to the
                        image NEW of the same program (only read; small ones, each is unpacked eight times)
  --inspect IMAGE [hash] [crc]
                        what the readers make of an image that has no unpacked reference; "hash" compares every file
                        with the SHA-256 list of the bundle's code signature, "crc" the partition with its checksum
  --install-lzma        the installer, as with --install, on the reference image packed again with LZMA (a few minutes
                        more, and room for that copy)
  --install-copy IMAGE  the consuming installer on a copy of such an image (the copy is used up; needs room for the
                        image and the game), stopped three ways; the result compared with the code signature's list

The modes --links-only, --lzfse-only, --lzma-only and --inspect change nothing but their own jar and work in work/test_dmg_ro; the
others work in work/test_dmg. A run empties its work folder first. Two runs must never share one: on 2026-12-06 a second run emptied the folder
under an installer test that was twenty minutes in. So a run holds a lock on its folder for as long as it lives, and
a run that finds the lock held stops before it touches anything.
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
import steam_libs  # noqa: E402
import toolchain  # noqa: E402
import udif_images  # noqa: E402

KT = ROOT / "android-app" / "src" / "main" / "kotlin" / "com" / "K1rAQu" / "Machlator"
HERE = Path(__file__).resolve().parent
SOURCES = [KT / "Plist.kt", KT / "Lzfse.kt", KT / "Bzip2.kt", KT / "ImageSource.kt", KT / "DmgImage.kt", KT / "ApfsVolume.kt", KT / "ImageFs.kt", KT / "DmgInstaller.kt",
           KT / "DmgTrouble.kt", HERE / "KeepInstallTest.kt", HERE / "UpdateInstallTest.kt",
           KT / "MacBundle.kt", KT / "LaunchScript.kt", HERE / "XzImageTest.kt",
           HERE / "DmgTest.kt", HERE / "DmgInstallTest.kt", HERE / "LzfseTest.kt", HERE / "DmgInspect.kt", HERE / "LinkTest.kt"]
# Real LZFSE data for the decoder test (read-only): an asset catalogue with LZFSE-packed images.
LZFSE_SAMPLES = [Path(r"F:\CP2077\Cyberpunk2077.app\Contents\Resources\Assets.car")]
# (image, folder that holds the unpacked .app) on the developer's machine, both read-only.
IMAGES = [(Path(r"D:\Ports\Stray\Stray.v1.5.MacOS-ARM.dmg"), Path(r"D:\Ports\Stray\game"))]
KNOWN_MODES = {"--full", "--install", "--links-only", "--lzfse-only", "--lzma-only", "--keep-only", "--update-only", "--inspect", "--install-copy", "--install-lzma"}


def lock_folder(work: Path):
    """Takes the lock of a work folder for the life of this process, or returns None when another run holds it.

    The lock is a byte range locked in a file beside the folder; the system releases it when the process ends, however
    it ends, so a lock is never left behind by a run that was killed."""
    work.parent.mkdir(parents=True, exist_ok=True)
    handle = open(work.with_name(work.name + ".lock"), "a+")
    try:
        if sys.platform == "win32":
            import msvcrt
            handle.seek(0)
            msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        handle.close()
        return None
    handle.seek(0)
    handle.truncate()
    handle.write(f"{os.getpid()}\n")
    handle.flush()
    return handle


def main() -> int:
    # A mode this script does not know is refused: an older copy of it took "--links-only" for the default mode and
    # emptied the shared work folder.
    unknown = [a for a in sys.argv[1:] if a.startswith("--") and a not in KNOWN_MODES]
    if unknown:
        print(f"unknown mode {unknown[0]}; see the usage at the top of this file. Nothing was touched.")
        return 2
    tc = toolchain.find()
    links_only = "--links-only" in sys.argv
    # Modes that change nothing but their own jar (links, the decoder, inspecting an image) work in a folder of their
    # own, so they can run beside a long installer test in work/test_dmg.
    read_only = links_only or "--lzfse-only" in sys.argv or "--lzma-only" in sys.argv or "--inspect" in sys.argv
    work = ROOT / "work" / ("test_dmg_ro" if read_only else "test_dmg")
    lock = lock_folder(work)
    if lock is None:
        print(f"another test run is using {work} (its lock is held): this run stops here, nothing was touched.")
        return 3
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    jar = work / "dmg_test.jar"
    xz_jar = steam_libs.one("xz")
    cmd = [str(tc.kotlinc), "-jvm-target", "17", "-nowarn", "-cp", str(xz_jar), "-d", str(jar), *[str(s) for s in SOURCES]]
    print(">>", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, env=tc.env())
    java = Path(tc.env()["JAVA_HOME"]) / "bin" / ("java.exe" if sys.platform == "win32" else "java")
    classpath = os.pathsep.join(str(p) for p in (jar, tc.kotlin_stdlib, xz_jar))

    def run(main_class: str, *args: str, heap: str = "1g") -> int:
        line = [str(java), f"-Xmx{heap}", "-cp", classpath, main_class, *args]
        print(">>", " ".join(line), flush=True)
        return subprocess.run(line).returncode

    def install(image: Path, reference: str, lzma: bool = False) -> int:
        copy = work / "copy.dmg"
        print(f">> {'packing again with LZMA' if lzma else 'copying'}: {image} to {copy} (the installer uses the copy up)", flush=True)
        if lzma:
            udif_images.repack(image, copy)
        else:
            shutil.copyfile(image, copy)
        (work / "installed").mkdir()
        return run("DmgInstallTestKt", str(copy), str(work / "installed"), str(work / "journal"), reference, heap="2g")

    if "--inspect" in sys.argv:
        return run("DmgInspectKt", *sys.argv[sys.argv.index("--inspect") + 1:], heap="2g")
    if "--install-copy" in sys.argv:
        return install(Path(sys.argv[sys.argv.index("--install-copy") + 1]), "-")

    (work / "lzma").mkdir()
    udif_images.write_samples(work / "lzma")
    (work / "update").mkdir()
    if "--update-only" in sys.argv:
        return run("UpdateInstallTestKt", str(work / "lzma"), str(work / "update"), *sys.argv[sys.argv.index("--update-only") + 1:])
    rc = run("XzImageTestKt", str(work / "lzma")) if not links_only else 0
    if "--lzma-only" in sys.argv:
        return rc
    (work / "keep").mkdir()
    real = sys.argv[sys.argv.index("--keep-only") + 1:] if "--keep-only" in sys.argv else []
    rc |= run("KeepInstallTestKt", str(work / "lzma"), str(work / "keep"), *real) if not links_only else 0
    if "--keep-only" in sys.argv:
        return rc
    rc |= run("UpdateInstallTestKt", str(work / "lzma"), str(work / "update")) if not links_only else 0
    (work / "links").mkdir()
    rc |= run("LinkTestKt", str(work / "links"))
    if links_only:
        return rc
    for sample in LZFSE_SAMPLES:
        if not sample.is_file():
            print(f"-- no LZFSE sample at {sample}, decoder test skipped")
            continue
        rc |= run("LzfseTestKt", str(sample))
    if "--lzfse-only" in sys.argv:
        return rc
    present = [(i, r) for i, r in IMAGES if i.is_file() and r.is_dir()]
    if not present:
        print("-- no reference disk image on this machine: reader and installer tests skipped")
    for image, ref in present:
        rc |= run("DmgTestKt", str(image), str(ref), *(["full"] if "--full" in sys.argv else []))
        if "--install" in sys.argv or "--install-lzma" in sys.argv:
            rc |= install(image, str(ref), lzma="--install-lzma" in sys.argv)
    return rc


if __name__ == "__main__":
    sys.exit(main())
