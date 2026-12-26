#!/usr/bin/env python3
"""The phone's cache of a PC's game (runtime/vfs/net_cache.cpp and net_client.cpp, as they are) against the real Machlator
Host (tools/machlator_host.py) over loopback, on Linux: from Windows it runs itself in WSL. net_cache_test.cpp says what is
checked; built plain, with ASan + UBSan and with TSan.

    python tests/test_nethost/run_net_cache_test.py [--build-only] [--runtime <the runtime folder of another tree>]
"""

from __future__ import annotations

import argparse
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

TEST_DIR = Path(__file__).resolve().parent
ROOT = TEST_DIR.parents[1]
BUILDS = [("O2", "-O2"), ("asan", "-O1 -fsanitize=address,undefined -fno-omit-frame-pointer"), ("tsan", "-O1 -fsanitize=thread")]


def in_wsl() -> int:
    def linux(p: str) -> str:
        p = str(Path(p).resolve())
        return f"/mnt/{p[0].lower()}{p[2:]}".replace("\\", "/")

    given = sys.argv[1:]
    args = [linux(a) if i and given[i - 1] == "--runtime" else a for i, a in enumerate(given)]
    return subprocess.run(["wsl", "-e", "python3", linux(__file__), *args]).returncode


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-only", action="store_true")
    ap.add_argument("--runtime", default=str(ROOT / "runtime"))
    args = ap.parse_args()
    if sys.platform == "win32":
        return in_wsl()

    sys.dont_write_bytecode = True
    work = Path(tempfile.mkdtemp(prefix="mlr_net_cache_"))
    proc = None
    try:
        rt = Path(args.runtime)
        src = work / "src" / "tests" / "test_nethost"  # the test includes ../../runtime
        src.mkdir(parents=True)
        shutil.copy(TEST_DIR / "net_cache_test.cpp", src)
        os.symlink(rt, work / "src" / "runtime")
        sources = [rt / "vfs" / "net_cache.cpp", rt / "vfs" / "net_client.cpp", rt / "vfs" / "net_crypto.cpp",
                   rt / "darwin" / "darwin_commoncrypto.cpp"]
        builds = [subprocess.Popen(["g++", "-std=c++20", "-g", "-Wall", "-Wextra", *flags.split(), str(src / "net_cache_test.cpp"),
                                    *map(str, sources), "-o", str(work / name), "-lpthread"]) for name, flags in BUILDS]
        if any([p.wait() != 0 for p in builds]):
            print("the build failed")
            return 1
        if args.build_only:
            return 0

        sys.path.insert(0, str(TEST_DIR))
        import run_nethost_test as host_test

        games = work / "games"
        (games / "data").mkdir(parents=True)
        (games / "small").mkdir()
        subprocess.run([str(work / "O2"), "make", str(games)], check=True)
        tcp, udp = host_test.free_port(socket.SOCK_STREAM), host_test.free_port(socket.SOCK_DGRAM)
        with open(work / "host_out.txt", "wb") as out:
            proc = subprocess.Popen([sys.executable, "-u", host_test.HOST_PY, str(games), "--config", str(work / "host.json"),
                                     "--port", str(tcp), "--udp-port", str(udp), "--bind", "127.0.0.1", "--name", "Test PC"],
                                    stdin=subprocess.PIPE, stdout=out, stderr=subprocess.STDOUT)
        for _ in range(100):
            try:
                socket.create_connection(("127.0.0.1", tcp), timeout=0.2).close()
                break
            except OSError:
                time.sleep(0.1)
        status, cid, key = host_test.pair(tcp, proc, None)
        if status != 0:
            print(f"pairing failed: {status}")
            return 1
        bad = []
        for name, _ in BUILDS:
            print(f"--- {name}", flush=True)
            phone = work / f"phone_{name}"
            phone.mkdir()
            r = subprocess.run([str(work / name), str(tcp), cid, key.hex(), "games", str(phone), "6"], timeout=400)
            if r.returncode != 0:
                bad.append(f"{name} ({r.returncode})")
            shutil.rmtree(phone)
        print(f"FAILED: {', '.join(bad)}" if bad else "ALL OK")
        return 1 if bad else 0
    finally:
        if proc:
            proc.terminate()
            proc.wait(10)
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
