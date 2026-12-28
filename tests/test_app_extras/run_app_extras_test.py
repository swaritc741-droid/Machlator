#!/usr/bin/env python3
"""Runs the application extras (runtime/frameworks/frameworks_app_extra.inl) on this PC through WSL: a static x86_64
Android executable, as in tests/test_curl, with the ObjC runtime, the frameworks and an app folder made here (a storyboard
compiled the way ibtool lays it out: binary property lists). What the test never reaches stays unlinked."""

from __future__ import annotations

import datetime
import plistlib
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "app_extras_test"

sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402


def wsl_path(p: Path) -> str:
    s = str(p.resolve())
    return f"/mnt/{s[0].lower()}/" + s[3:].replace("\\", "/") if s[1] == ":" else s


def write_nib(path: Path, *names: str) -> None:
    """A keyed archive that names these strings, each as the class name of an object."""
    objects: list = ["$null"]
    for name in names:
        objects += [{"NSClassName": plistlib.UID(len(objects) + 1)}, name]
    archive = {"$version": 100000, "$archiver": "NSKeyedArchiver", "$top": {"IB.objectdata": plistlib.UID(1)}, "$objects": objects}
    path.write_bytes(plistlib.dumps(archive, fmt=plistlib.FMT_BINARY))


class Nib:
    """A keyed archive with classes, references and connections, as ibtool writes one."""

    def __init__(self) -> None:
        self.objects: list = ["$null"]
        self.classes: dict[str, plistlib.UID] = {}

    def add(self, value) -> plistlib.UID:
        self.objects.append(value)
        return plistlib.UID(len(self.objects) - 1)

    def make(self, cls: str, **keys) -> plistlib.UID:
        if cls not in self.classes:
            self.classes[cls] = self.add({"$classname": cls, "$classes": [cls, "NSObject"]})
        return self.add({"$class": self.classes[cls], **{k: self.add(v) if isinstance(v, str) else v for k, v in keys.items()}})

    def save(self, path: Path) -> None:
        archive = {"$version": 100000, "$archiver": "NSKeyedArchiver", "$top": {"IB.objectdata": plistlib.UID(1)}, "$objects": self.objects}
        path.write_bytes(plistlib.dumps(archive, fmt=plistlib.FMT_BINARY))


def make_code_storyboard(board: Path) -> None:
    """The layout of Xcode's template, found in Path of Exile: three nibs, the controller of the window's content described
    inside the nib of the window's controller. The program opens it itself."""
    board.mkdir(parents=True)
    window, view = "NSWindowController-B8D-0N-5wS", "XfG-lQ-9wD-view-m2S-Jp-Qdl"
    (board / "Info.plist").write_bytes(plistlib.dumps({
        "NSStoryboardDesignatedEntryPointIdentifier": window, "NSStoryboardMainMenu": "MainMenu",
        "NSViewControllerIdentifiersToNibNames": {"MainMenu": "MainMenu", window: window}}, fmt=plistlib.FMT_BINARY))
    write_nib(board / "MainMenu.nib", "NSApplication", "NSMenu")
    n = Nib()
    wc = n.make("NSWindowController")
    w = n.make("NSWindowTemplate", NSWindowClass="NSWindow", NSWindowTitle="Path of the Test")
    n.make("NSClassSwapper", NSClassName="ClientViewController", NSOriginalClassName="NSViewController", NSNibName=view)
    n.make("NSNibOutletConnector", NSSource=wc, NSDestination=w, NSLabel="window")
    n.save(board / f"{window}.nib")
    n = Nib()
    owner = n.make("NSCustomObject", NSClassName="ClientViewController")
    metal = n.make("NSCustomView", NSClassName="MTKView")
    panel = n.make("NSCustomObject", NSClassName="LoginPanel")
    button = n.make("NSButton")
    n.make("NSNibOutletConnector", NSSource=owner, NSDestination=panel, NSLabel="loginPanel")
    n.make("NSNibOutletConnector", NSSource=owner, NSDestination=metal, NSLabel="view")
    n.make("NSNibControlConnector", NSSource=button, NSDestination=panel, NSLabel="login:")
    n.save(board / f"{view}.nib")


def make_main_nibs(folder: Path) -> None:
    """Main nibs that say in different ways which class is the application's delegate."""
    folder.mkdir(exist_ok=True)
    # What ibtool writes for Unity's player: the class's name with the next string right behind it, whose marker is a letter.
    n = Nib()
    name, label = n.add("PlayerDelegateOfTest"), n.add("delegate")
    owner = n.make("NSCustomObject", NSClassName="NSApplication")
    player = n.make("NSCustomObject", NSClassName=name)
    n.make("NSCustomObject", NSClassName="HelperOfTest")
    window, watcher = n.make("NSWindowTemplate", NSWindowClass="GameWindow"), n.make("NSCustomObject", NSClassName="WindowWatcherOfTest")
    n.make("NSNibOutletConnector", NSSource=window, NSDestination=watcher, NSLabel=label)
    n.make("NSNibOutletConnector", NSSource=owner, NSDestination=player, NSLabel=label)
    n.save(folder / "Connected.nib")
    n = Nib()
    n.add("PlayerDelegateOfTest")
    n.add("delegate")
    n.make("NSCustomObject", NSClassName="WindowWatcherOfTest")
    n.save(folder / "Named.nib")
    for file in ("Connected.nib", "Named.nib"):
        assert b"PlayerDelegateOfTestX" in (folder / file).read_bytes()  # what a search of the raw bytes trips over
    write_nib(folder / "Silent.nib", "NSApplication", "NSMenu")
    (folder / "Archive.nib").write_bytes(b"NIBArchive\x01\0\0\0\x0a\0\0\0\x95\x80PlayerDelegateOfTest\0\x94\x80WindowWatcherOfTest\0")


def make_app() -> Path:
    app = WORK / "Game.app"
    if app.exists():
        shutil.rmtree(app)
    board = app / "Contents" / "Resources" / "Base.lproj" / "Main.storyboardc"
    board.mkdir(parents=True)
    make_code_storyboard(app / "Contents" / "Resources" / "Client.storyboardc")
    (app / "Contents" / "Info.plist").write_bytes(plistlib.dumps({
        "CFBundleExecutable": "game", "NSPrincipalClass": "GameApplication", "NSMainStoryboardFile": "Main"}))
    window, client, login = "NSWindowController-B8D-0N-5wS", "NSViewController-XfG-lQ-9wD", "NSViewController-L0g-In-pnl"
    client_view, login_view = "XfG-lQ-9wD-view-m2S-Jp-Qdl", "L0g-In-pnl-view-v1W-aa-Bcd"
    (board / "Info.plist").write_bytes(plistlib.dumps({
        "NSStoryboardDesignatedEntryPointIdentifier": window,
        "NSStoryboardMainMenu": "MainMenu",
        "NSViewControllerIdentifiersToNibNames": {window: window, client: client, "Client": client, "Login": login},
        "NSStoryboardVersion": 1}, fmt=plistlib.FMT_BINARY))
    write_nib(board / "MainMenu.nib", "NSApplication", "NSMenu", "AppDelegate")
    write_nib(board / f"{window}.nib", "NSWindowController", "NSWindowTemplate", "NSWindow", "GameWindow", "NSView", client)
    write_nib(board / f"{client}.nib", "ClientViewController", client_view)
    write_nib(board / f"{client_view}.nib", "ClientViewController", "MTKView", "NSView", "NSTextField")
    write_nib(board / f"{login}.nib", "NSViewController", login_view)
    write_nib(board / f"{login_view}.nib", "NSViewController", "NSTextField", "NSSecureTextField", "LoginPanel")
    return app


LIST = {"text": 'a <b> & "c" \u00e9\U0001f600', "minus": -5, "big": 9007199254740993, "real": 0.1, "yes": True, "no": False,
        "bytes": bytes(range(256)), "date": datetime.datetime(2025, 6, 15, 15, 6, 40), "list": list(range(19)) + ["last"],
        "nested": {"empty": {}, "none": [], "wide": 70000, "long": "x" * 300}}


def main() -> int:
    tc = toolchain.find()
    WORK.mkdir(parents=True, exist_ok=True)
    app = make_app()
    lists = WORK / "lists"
    lists.mkdir(exist_ok=True)
    (lists / "lists.plist").write_bytes(plistlib.dumps(LIST))
    (lists / "lists.bin").write_bytes(plistlib.dumps(LIST, fmt=plistlib.FMT_BINARY))
    for ext, fmt in ((".plist", plistlib.FMT_XML), (".bin", plistlib.FMT_BINARY)):
        (lists / f"array{ext}").write_bytes(plistlib.dumps([True, LIST, "end"], fmt=fmt))
        contents = lists / f"Other{ext}.app" / "Contents"
        contents.mkdir(parents=True, exist_ok=True)
        (contents / "Info.plist").write_bytes(plistlib.dumps({
            "CFBundleExecutable": "other", "CFBundleIdentifier": "test.other", "NXOnDevice": True, "More": LIST}, fmt=fmt))
    info = plistlib.loads((app / "Contents" / "Info.plist").read_bytes())
    (lists / "Game.plist.bin").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_BINARY))
    make_main_nibs(lists / "nibs")
    (lists / "bad.plist").write_text("not a list", encoding="utf-8")
    (lists / "empty.plist").write_bytes(b"")
    (lists / "macroman.txt").write_bytes(bytes(range(128, 256)).decode("mac_roman").encode("utf-8"))
    for name in ("out.plist", "out.bin"):
        (lists / name).unlink(missing_ok=True)
    exe = WORK / "app_extras_test"
    rt = ROOT / "runtime"
    sources = (TEST_DIR / "app_extras_test.cpp", rt / "objc" / "objc_runtime.cpp", TEST_DIR / "frameworks_core_pc.cpp",
               rt / "frameworks" / "frameworks_ext.cpp", rt / "frameworks" / "host_net_util.cpp",
               rt / "frameworks" / "secure_transport.cpp", rt / "frameworks" / "core_haptics.cpp", rt / "loader" / "symbol_resolver.cpp",
               rt / "frameworks" / "av_audio_nodes.cpp", rt / "audio" / "audio_converter.cpp",
               rt / "frameworks" / "image_decode.cpp",
               rt / "loader" / "macho_parser.cpp", rt / "loader" / "macho_mapper.cpp", rt / "loader" / "dyld_compat.cpp",
               rt / "engines" / "unity" / "apple_gamecontroller_plugin.cpp", rt / "engines" / "dotnet" / "native_aot.cpp")
    clang = [str(tc.ndk_tool("clang++")), "--target=x86_64-linux-android34"]

    def compile_one(src: Path) -> str:
        obj = WORK / (src.stem + ".o")
        obj.unlink(missing_ok=True)
        subprocess.run([*clang, "-std=c++20", "-O1", "-g", "-w", "-I", str(rt), "-c", str(src), "-o", str(obj)], check=True)
        return str(obj)

    with ThreadPoolExecutor(4) as pool:
        objects = list(pool.map(compile_one, sources))
    subprocess.run([*clang, "-static", "-Wl,--unresolved-symbols=ignore-all", *objects, "-o", str(exe)], check=True)
    script = (f"d=$(mktemp -d) && cp '{wsl_path(exe)}' $d/ && cp -r '{wsl_path(app)}' $d/Game.app && cp -r '{wsl_path(lists)}'/* $d/ && "
              f"chmod +x $d/app_extras_test && {'APP_EXTRAS_LOG=1 ' if '--log' in sys.argv else ''}"
              f"$d/app_extras_test $d/Game.app; r=$?; "
              # The same start-up (application class, storyboard) named by a binary Info.plist.
              f"cp $d/Game.plist.bin $d/Game.app/Contents/Info.plist && $d/app_extras_test $d/Game.app || r=1; cp $d/out.* '{wsl_path(lists)}'/; rm -rf $d; exit $r")
    rc = subprocess.run(["wsl", "-e", "bash", "-c", script]).returncode
    for name in ("out.plist", "out.bin"):  # what the runtime wrote, read by another program
        try:
            same = plistlib.loads((lists / name).read_bytes()) == LIST
        except Exception as e:  # noqa: BLE001
            same, rc = False, rc or 1
            print(f"{name}: {e!r}")
        if not same:
            print(f"FAILED: {name} is not the list that was read")
            rc = rc or 1
    print("Application extras test:", "PASS" if rc == 0 else f"FAIL (exit code {rc})")
    return rc


if __name__ == "__main__":
    raise SystemExit(main())
