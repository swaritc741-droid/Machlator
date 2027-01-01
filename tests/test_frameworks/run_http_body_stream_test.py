#!/usr/bin/env python3
"""HTTPBodyStream failures must fail the request instead of sending a partial or 64 MiB-capped body.
Builds the production snapshot_request() and perform_host_request() extracted from runtime/frameworks/frameworks_net.inl
with clang++ (zig c++ as a fallback) and runs them against fake stream objects and a fake host on a Mac; no phone.

    python3 tests/test_frameworks/run_http_body_stream_test.py
Outputs go to work/http_body_stream_test/ (ignored by git).
"""

from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
TEST_DIR = Path(__file__).resolve().parent
WORK = ROOT / "work" / "http_body_stream_test"
NET = ROOT / "runtime" / "frameworks" / "frameworks_net.inl"


def compiler() -> list[str]:
    clang = shutil.which("clang++")
    if clang:
        return [clang]
    zig = shutil.which("zig")
    if zig:
        return [zig, "c++"]
    raise SystemExit("neither clang++ nor zig found")


def extract_function(text: str, signature: str) -> str:
    start = text.index(signature)
    open_at = text.index("{", start)
    depth = 0
    for i in range(open_at, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start:i + 1] + "\n"
    raise ValueError(f"{signature}: no closing brace")


def main() -> int:
    WORK.mkdir(parents=True, exist_ok=True)
    text = NET.read_text(encoding="utf-8")
    pieces = [
        extract_function(text, "bool is_epic_host(const std::string& host)"),
        extract_function(text, "bool net_log_first(const std::string& key)"),
        extract_function(text, "const char* url_error_text(int code)"),
        extract_function(text, "HostHttpRequest snapshot_request(void* req)"),
        extract_function(text, "void perform_host_request(const HostHttpRequest& req, HostHttpResponse& resp)"),
    ]
    (WORK / "snapshot_request.inc").write_text("\n".join(pieces), encoding="utf-8")
    exe = WORK / ("http_body_stream_test.exe" if sys.platform == "win32" else "http_body_stream_test")
    cmd = [*compiler(), "-std=c++20", "-O1", "-Wall", "-Wextra", "-I", str(WORK),
           str(TEST_DIR / "http_body_stream_test.cpp"), "-o", str(exe)]
    print(">>", " ".join(cmd), flush=True)
    build = subprocess.run(cmd)
    if build.returncode != 0:
        return build.returncode
    print(f">> {exe}", flush=True)
    return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
