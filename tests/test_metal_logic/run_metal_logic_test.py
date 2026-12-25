#!/usr/bin/env python3
"""Builds the Metal layer's device-free logic tests and runs them on this PC, through WSL: no phone, GPU or game.
With names: only those tests."""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
TESTS = {
    "compile_governor": ["tests/test_metal_logic/compile_governor_test.cpp",
                         "runtime/graphics/metal/compile_governor.cpp"],
    "bake_skip": ["tests/test_metal_logic/bake_skip_test.cpp"],
    "copy_wait": ["tests/test_metal_logic/copy_wait_test.cpp"],
    "draw_trail": ["tests/test_metal_logic/draw_trail_test.cpp"],
    "lost_pipelines": ["tests/test_metal_logic/lost_pipelines_test.cpp"],
    "driver_heap": ["tests/test_metal_logic/driver_heap_test.cpp"],
    "heat_hold": ["tests/test_metal_logic/heat_hold_test.cpp"],
    "group_rules": ["tests/test_metal_logic/group_rules_test.cpp"],
    "group_size": ["tests/test_metal_logic/group_size_test.cpp"],
    "scene_detail": ["tests/test_metal_logic/scene_detail_test.cpp"],
    "function_index": ["tests/test_metal_logic/function_index_test.cpp"],
    "gpu_addresses": ["tests/test_metal_logic/gpu_addresses_test.cpp"],
    "metal4_tables": ["tests/test_metal_logic/metal4_tables_test.cpp"],
    "open_cmdbufs": ["tests/test_metal_logic/open_cmdbufs_test.cpp"],
    "pass_skip_command": ["tests/test_metal_logic/pass_skip_command_test.cpp"],
    "particles": ["tests/test_metal_logic/particles_test.cpp"],
    "present_fit": ["tests/test_metal_logic/present_fit_test.cpp"],
    "present_pacing": ["tests/test_metal_logic/present_pacing_test.cpp"],
    "pso_wait": ["tests/test_metal_logic/pso_wait_test.cpp"],
    "readback_run": ["tests/test_metal_logic/readback_run_test.cpp"],
    "scene_rule": ["tests/test_metal_logic/scene_rule_test.cpp"],
    "shared_memory_regions": ["tests/test_metal_logic/shared_memory_regions_test.cpp"],
    "span_index": ["tests/test_metal_logic/span_index_test.cpp"],
    "spirv_undef": ["tests/test_metal_logic/spirv_undef_test.cpp"],
    "split_pass": ["tests/test_metal_logic/split_pass_test.cpp"],
    "vis_slots": ["tests/test_metal_logic/vis_slots_test.cpp"],
    "varying_link": ["tests/test_metal_logic/varying_link_test.cpp"],
    "turnip_patch": ["tests/test_metal_logic/turnip_patch_test.cpp"],
    "mali_texture_budget": ["tests/test_metal_logic/mali_texture_budget_test.cpp"],
}
OUT = "/tmp/mlr_metal_logic_test"


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def main() -> int:
    root = wsl_path(ROOT)
    script = ["set -e", f"mkdir -p {OUT}"]
    only = sys.argv[1:]
    for name, sources in TESTS.items():
        if only and name not in only:
            continue
        srcs = " ".join(f"{root}/{s}" for s in sources)
        for kind, flags in (("O2", "-O2"), ("asan", "-O1 -fsanitize=address,undefined"), ("tsan", "-O1 -fsanitize=thread")):
            script.append(f"g++ -std=c++20 {flags} -Wall -Wextra -g -pthread -I{root}/runtime {srcs} -o {OUT}/{name}_{kind}")
            script.append(f"echo '== {name} {kind}' && {OUT}/{name}_{kind}")
    return subprocess.run(["wsl", "-e", "bash", "-c", "\n".join(script)]).returncode


if __name__ == "__main__":
    sys.exit(main())
