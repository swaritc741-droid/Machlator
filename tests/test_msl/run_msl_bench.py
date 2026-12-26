#!/usr/bin/env python3
"""PC bench of the MSL source compiler: MSL -> AirModule -> SPIR-V -> spirv-val over a directory of *.metal files.

Usage: python -I tests/test_msl/run_msl_bench.py <src_dir> [--filter SUBSTR] [--no-val] [--show N] [--jobs N]
                                                [--runtime-log LOG]

<src_dir> holds MSL sources extracted from a game for analysis (outside the repository; game shader sources never go
into it). Builds tests/test_msl/msl_bench_main.cpp with the compiler and the AIR -> SPIR-V translator (zig c++), runs
it, groups compile errors by kind, validates every module with spirv-val (Vulkan 1.3) and prints "X of N pass".
--runtime-log: a Machlator log; every "newLibraryWithSource #k (len=L): ...: <source head>" in it is matched to a
source of <src_dir> by length and head -- the sources the runtime really receives must be ones the bench compiles.
Outputs go to work/msl_bench/ (results.tsv, val_errors.txt, spv/).
"""
import argparse
import collections
import concurrent.futures
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
WORK = ROOT / "work" / "msl_bench"
METAL = ROOT / "runtime" / "graphics" / "metal"
TRANSLATOR = [METAL / f"{n}.cpp" for n in (
    "air_decode", "air_layout", "air_const_hoist", "air_rt_link", "air_lower", "air_lower_interface",
    "air_lower_memory", "air_lower_cfg", "air_lower_ops", "air_lower_textures", "air_lower_matrix", "air_lower_mesh",
    "air_lower_builtins",
    "air_cfg_struct", "metal_shaders", "spirv_relaxed", "constexpr_sampler")] + [
    ROOT / "tests" / "test_shaders" / "air_warn_stub.cpp"]  # metal_shaders.cpp's warning collector (core/logger.cpp)
COMPILER = [METAL / f"{n}.cpp" for n in ("msl_preprocess", "msl_lexer", "msl_parser", "msl_to_air")]
HEADERS = list(METAL.glob("*.hpp")) + list(METAL.glob("msl_*.inl"))
SOURCES = [ROOT / "tests" / "test_msl" / "msl_bench_main.cpp"] + COMPILER + TRANSLATOR


def find_spirv_val():
    sys.path.insert(0, str(ROOT / "tools"))
    import toolchain
    try:
        cand = toolchain.find().shader_tool("spirv-val")
    except SystemExit as e:
        print(f"spirv-val unavailable: {e}", file=sys.stderr)
        return None
    return cand if cand.exists() else None


sys.path.insert(0, str(ROOT / "tools"))
import host_load  # noqa: E402

BASE_CMD = ["zig", "c++", "-target", "x86_64-windows-gnu", "-std=c++20", "-O1", "-g0", "-w", "-I", str(ROOT / "runtime")]


def build_objects(sources, extra_flags=()):
    """One object per source in work/msl_bench/obj (rebuilt when it or any header is newer). Returns (objects,
    rebuilt anything)."""
    obj_dir = WORK / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)
    newest_header = max(p.stat().st_mtime for p in HEADERS)
    base = BASE_CMD + list(extra_flags)
    jobs = []
    objs = []
    for s in sources:
        o = obj_dir / (s.stem + ".o")
        objs.append(o)
        if not o.exists() or o.stat().st_mtime < max(s.stat().st_mtime, newest_header):
            jobs.append((s, o))
    if jobs:
        print(">> zig c++ -c:", ", ".join(s.stem for s, _ in jobs), flush=True)

        def compile_one(job):
            s, o = job
            r = subprocess.run(base + ["-c", str(s), "-o", str(o)], capture_output=True, text=True)
            return s, r

        host_load.wait_for_ram("compiling the MSL bench", 1536)
        with concurrent.futures.ThreadPoolExecutor(max_workers=host_load.worker_count()) as pool:
            for s, r in pool.map(compile_one, jobs):
                if r.returncode != 0:
                    sys.stderr.write(r.stderr[-6000:])
                    raise SystemExit(f"compile failed: {s.name}")
    return objs, bool(jobs)


def build():
    exe = WORK / "msl_bench.exe"
    objs, rebuilt = build_objects(SOURCES)
    if rebuilt or not exe.exists():
        subprocess.run(BASE_CMD + [str(o) for o in objs] + ["-o", str(exe)], check=True)
    return exe


def normalize(reason):
    reason = re.sub(r"^\d+:\d+: ", "", reason)
    reason = re.sub(r"'[^']*'", "'?'", reason)
    reason = re.sub(r"0x[0-9a-fA-F]+", "X", reason)
    return re.sub(r"\d+", "N", reason)


def check_runtime_log(log_path, src_dir):
    """Matches the MSL sources a runtime log shows to the bench's sources (length + head)."""
    by_len = collections.defaultdict(list)
    for p in Path(src_dir).glob("*.metal"):
        data = p.read_bytes()
        by_len[len(data)].append((p.stem, data.decode("utf-8", "replace")))
    lines = Path(log_path).read_text(encoding="utf-8", errors="replace").splitlines()
    head_re = re.compile(r"newLibraryWithSource #(\d+) \(len=(\d+)\): .*?: (#include.*)$")
    total = matched = 0
    unmatched = []
    i = 0
    while i < len(lines):
        m = head_re.search(lines[i])
        i += 1
        if not m:
            continue
        num, length, head = int(m.group(1)), int(m.group(2)), [m.group(3)]
        while i < len(lines) and not lines[i].startswith("[20"):
            head.append(lines[i])
            i += 1
        text = "\n".join(head)
        total += 1
        cands = [stem for stem, src in by_len.get(length, []) if src.replace("\r\n", "\n").startswith(text)]
        if cands:
            matched += 1
        else:
            unmatched.append((num, length))
    print(f"-- runtime log: {matched} of {total} logged sources match a bench source (length + head) --")
    for num, length in unmatched[:20]:
        print(f"   no match: #{num} len={length}")
    return matched == total


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src_dir")
    ap.add_argument("--filter", default="")
    ap.add_argument("--no-val", action="store_true")
    ap.add_argument("--show", type=int, default=40)
    ap.add_argument("--jobs", type=int, default=host_load.worker_count())
    ap.add_argument("--runtime-log", default="")
    args = ap.parse_args()
    host_load.be_gentle()
    args.jobs = min(args.jobs, host_load.worker_count())

    if args.runtime_log:
        check_runtime_log(args.runtime_log, args.src_dir)

    exe = build()
    out_dir = WORK / "spv"
    out_dir.mkdir(parents=True, exist_ok=True)
    for f in out_dir.glob("*.spv"):
        f.unlink()
    cmd = [str(exe), args.src_dir, str(out_dir)] + ([args.filter] if args.filter else [])
    res = subprocess.run(cmd, capture_output=True, text=True)
    (WORK / "results.tsv").write_text(res.stdout, encoding="utf-8")
    sys.stderr.write(res.stderr[-4000:])
    if res.returncode != 0:
        print(f"bench exited with {res.returncode}")

    files = set()
    failed_files = set()
    fails = collections.Counter()
    fail_examples = {}
    per_stage = collections.Counter()
    for line in res.stdout.splitlines():
        parts = line.split("\t")
        if len(parts) < 5:
            continue
        stem, entry, stage, status, reason = parts[:5]
        files.add(stem)
        per_stage[(stage, status)] += 1
        if status == "fail":
            failed_files.add(stem)
            key = f"{stage} | {normalize(reason)}"[:200]
            fails[key] += 1
            fail_examples.setdefault(key, f"{stem}: {reason[:160]}")
    print("results by stage:", dict(sorted(per_stage.items())))
    print(f"-- compile failures: {len(failed_files)} files (top {args.show} kinds) --")
    for key, n in fails.most_common(args.show):
        print(f"{n:6d} {key}\n         e.g. {fail_examples[key]}")

    bad_files = set()
    if not args.no_val:
        val = find_spirv_val()
        if not val:
            print("spirv-val not found; skipping validation")
        else:
            val_errs = collections.Counter()
            examples = {}

            def validate(spv):
                r = subprocess.run([str(val), "--target-env", "vulkan1.3", str(spv)], capture_output=True, text=True)
                return spv, r.returncode, (r.stderr or r.stdout)

            spvs = sorted(out_dir.glob("*.spv"))
            with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
                for spv, rc, text in pool.map(validate, spvs):
                    if rc != 0:
                        bad_files.add(spv.name.split(".")[0])
                        msg = text.strip().splitlines()
                        key = normalize(msg[0] if msg else "?")[:180]
                        val_errs[key] += 1
                        examples.setdefault(key, spv.name)
            print(f"-- spirv-val (vulkan1.3): {len(spvs) - sum(val_errs.values())} valid / "
                  f"{sum(val_errs.values())} invalid of {len(spvs)} modules --")
            for key, n in val_errs.most_common(args.show):
                print(f"{n:6d} {key}   e.g. {examples[key]}")
            (WORK / "val_errors.txt").write_text(
                "\n".join(f"{n}\t{k}\t{examples[k]}" for k, n in val_errs.most_common()), encoding="utf-8")
    passing = len(files - failed_files - bad_files)
    print(f"== {passing} of {len(files)} sources pass (compiled{'' if args.no_val else ' and valid'}) ==")
    return 0


if __name__ == "__main__":
    sys.exit(main())
