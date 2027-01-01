#!/usr/bin/env python3
"""zip::extract does not write through a pre-existing symlinked folder below the destination. Runs here with
clang++ (zig c++ as a fallback); no phone, no WSL. The archives are written by Python's zipfile: with the folder
entry that zips usually carry, without it, with a symbolic-link entry below the linked folder, and into a destination
root that is itself a link.

    python3 tests/test_frameworks/run_zip_symlink_test.py
"""

from __future__ import annotations

import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "zip_symlink_test"


def compiler() -> list[str]:
    clang = shutil.which("clang++")
    if clang:
        return [clang]
    zig = shutil.which("zig")
    if zig:
        return [zig, "c++"]
    raise SystemExit("neither clang++ nor zig found")


def make_archive(path: Path, folder_entry: bool, bad_file: bool = True) -> None:
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("before.txt", "before")
        if folder_entry:
            z.writestr("sub/", "")
        if bad_file:
            z.writestr("sub/bad.txt", "bad")
            z.writestr("after.txt", "after")
        link = zipfile.ZipInfo("sub/point" if bad_file else "sub/link")
        link.external_attr = 0o120777 << 16
        z.writestr(link, "../before.txt")


def scenario(exe: Path, name: str, folder_entry: bool, root_link: bool, link_entry: bool = False) -> bool:
    root = WORK / name
    root.mkdir(parents=True)
    (root / "outside").mkdir()
    make_archive(root / "archive.zip", folder_entry, bad_file=not link_entry)
    if root_link:
        (root / "real_dst").mkdir()
        (root / "dst").symlink_to("real_dst")
    else:
        (root / "dst").mkdir()
        (root / "dst" / "sub").symlink_to("../outside")
    mode = "ok" if root_link else "link-error" if link_entry else "error"
    print(f">> {exe} {root} {mode}", flush=True)
    return subprocess.run([str(exe), str(root), mode]).returncode == 0


def main() -> int:
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    exe = WORK / ("zip_symlink_test.exe" if sys.platform == "win32" else "zip_symlink_test")
    cmd = [*compiler(), "-std=c++20", "-O1", "-Wall", "-Wextra", "-DMLR_ZLIB_LINKED",
           str(TEST_DIR / "zip_symlink_test.cpp"), str(ROOT / "runtime" / "frameworks" / "zip_extract.cpp"),
           "-o", str(exe), "-lz"]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    ok = scenario(exe, "folder-entry", folder_entry=True, root_link=False)
    ok = scenario(exe, "file-entry", folder_entry=False, root_link=False) and ok
    ok = scenario(exe, "link-entry", folder_entry=False, root_link=False, link_entry=True) and ok
    ok = scenario(exe, "root-link", folder_entry=True, root_link=True) and ok
    print("zip symlink: OK" if ok else "zip symlink: FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
