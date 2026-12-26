#!/usr/bin/env python3
"""Builds tests/test_msl/msl_time_main.cpp (zig c++) and runs it over a directory of *.metal files.

Usage: python -I tests/test_msl/run_msl_time.py digest <src_dir> > before.tsv
       python -I tests/test_msl/run_msl_time.py time <src_dir> [runs]

A change that is only to make the compiler faster leaves the digest as it was, byte for byte: errors, AIR, SPIR-V, parameters.
Allocation costs more on the phone than here: a static build of the same file for x86_64 Android, run in WSL, comes closer.
Outputs go to work/msl_time/.
"""
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import run_msl_bench as bench  # noqa: E402

if len(sys.argv) < 3 or sys.argv[1] not in ("digest", "time"):
    sys.exit(__doc__)
bench.WORK = bench.ROOT / "work" / "msl_time"
bench.BASE_CMD = ["-O2" if f == "-O1" else f for f in bench.BASE_CMD]
sources = [bench.ROOT / "tests" / "test_msl" / "msl_time_main.cpp"] + bench.COMPILER + bench.TRANSLATOR
stdout, sys.stdout = sys.stdout, sys.stderr
objs, rebuilt = bench.build_objects(sources)
sys.stdout = stdout
exe = bench.WORK / "msl_time.exe"
if rebuilt or not exe.exists():
    subprocess.run(bench.BASE_CMD + [str(o) for o in objs] + ["-o", str(exe)], check=True)
sys.exit(subprocess.run([str(exe)] + sys.argv[1:]).returncode)
