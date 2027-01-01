#!/usr/bin/env python3
"""Builds the Metal layer's device-free logic tests and runs them on this PC, through WSL: no phone, GPU or game.
With names: only those tests."""

from __future__ import annotations

import concurrent.futures
import hashlib
import os
import re
import subprocess
import sys
from pathlib import Path, PureWindowsPath

ROOT = Path(__file__).resolve().parents[2]
TESTS = {
    "alloc_guard": ["tests/test_metal_logic/alloc_guard_test.cpp"],
    "compile_governor": ["tests/test_metal_logic/compile_governor_test.cpp",
                         "runtime/graphics/metal/compile_governor.cpp"],
    "args_refs": ["tests/test_metal_logic/args_refs_test.cpp"],
    "args_spare": ["tests/test_metal_logic/args_spare_test.cpp"],
    "begun_pipelines": ["tests/test_metal_logic/begun_pipelines_test.cpp"],
    "away_wait": ["tests/test_metal_logic/away_wait_test.cpp"],
    "bake_skip": ["tests/test_metal_logic/bake_skip_test.cpp"],
    "buffer_mirror": ["tests/test_metal_logic/buffer_mirror_test.cpp"],
    "cmd_parts": ["tests/test_metal_logic/cmd_parts_test.cpp"],
    "compute_run": ["tests/test_metal_logic/compute_run_test.cpp"],
    "constant_limit": ["tests/test_metal_logic/constant_limit_test.cpp"],
    "copy_wait": ["tests/test_metal_logic/copy_wait_test.cpp"],
    "cpu_copy": ["tests/test_metal_logic/cpu_copy_test.cpp"],
    "draw_merge_ids": ["tests/test_metal_logic/draw_merge_ids_test.cpp",
                       "runtime/graphics/metal/spirv_draw_merge.cpp"],
    "draw_trail": ["tests/test_metal_logic/draw_trail_test.cpp"],
    "enc_state": ["tests/test_metal_logic/enc_state_test.cpp"],
    "lost_pipelines": ["tests/test_metal_logic/lost_pipelines_test.cpp"],
    "empty_fragment": ["tests/test_metal_logic/empty_fragment_test.cpp"],
    "fault_point": ["tests/test_metal_logic/fault_point_test.cpp"],
    "fetch_order": ["tests/test_metal_logic/fetch_order_test.cpp"],
    "gpu_pauses": ["tests/test_metal_logic/gpu_pauses_test.cpp"],
    "placed_move": ["tests/test_metal_logic/placed_move_test.cpp"],
    "kgsl_range": ["tests/test_metal_logic/kgsl_range_test.cpp"],
    "event_order": ["tests/test_metal_logic/event_order_test.cpp"],
    "queue_ahead": ["tests/test_metal_logic/queue_ahead_test.cpp"],
    "queue_ahead_runtime": ["tests/test_metal_logic/queue_ahead_runtime_test.cpp"],
    "flash_rule": ["tests/test_metal_logic/flash_rule_test.cpp"],
    "heap_faults": ["tests/test_metal_logic/heap_faults_test.cpp"],
    "heap_pieces": ["tests/test_metal_logic/heap_pieces_test.cpp"],
    "heap_reserve": ["tests/test_metal_logic/heap_reserve_test.cpp"],
    "heap_rules": ["tests/test_metal_logic/heap_rules_test.cpp"],
    "heap_twins": ["tests/test_metal_logic/heap_twins_test.cpp"],
    "icb_batches": ["tests/test_metal_logic/icb_batches_test.cpp"],
    "lost_report": ["tests/test_metal_logic/lost_report_test.cpp"],
    "driver_crowd": ["tests/test_metal_logic/driver_crowd_test.cpp"],
    "driver_heap": ["tests/test_metal_logic/driver_heap_test.cpp"],
    "heat_hold": ["tests/test_metal_logic/heat_hold_test.cpp"],
    "hid_pad": ["tests/test_metal_logic/hid_pad_test.cpp"],  # the gamepad's: no other test here has its headers
    "group_loops": ["tests/test_metal_logic/group_loops_test.cpp"],
    "loop_guard": ["tests/test_metal_logic/loop_guard_test.cpp"],
    "group_rules": ["tests/test_metal_logic/group_rules_test.cpp"],
    "group_size": ["tests/test_metal_logic/group_size_test.cpp"],
    "scene_detail": ["tests/test_metal_logic/scene_detail_test.cpp"],
    "sampler_limit": ["tests/test_metal_logic/sampler_limit_test.cpp"],
    "show_note": ["tests/test_metal_logic/show_note_test.cpp"],
    "format_blocks": ["tests/test_metal_logic/format_blocks_test.cpp"],  # the Vulkan context's
    "format_rules": ["tests/test_metal_logic/format_rules_test.cpp"],
    "function_index": ["tests/test_metal_logic/function_index_test.cpp"],
    "gpu_addresses": ["tests/test_metal_logic/gpu_addresses_test.cpp"],
    "map_packer": ["tests/test_metal_logic/map_packer_test.cpp"],
    "lazy_code": ["tests/test_metal_logic/lazy_code_test.cpp"],        # the loader's
    "memory_names": ["tests/test_metal_logic/memory_names_test.cpp"],  # the memory report's
    "memory_views": ["tests/test_metal_logic/memory_views_test.cpp"],
    "mesh_fallback": ["tests/test_metal_logic/mesh_fallback_test.cpp"],
    "metal4_tables": ["tests/test_metal_logic/metal4_tables_test.cpp"],
    "msl_entries": ["tests/test_metal_logic/msl_entries_test.cpp"],
    "msl_known": ["tests/test_metal_logic/msl_known_test.cpp"],
    "msl_rescue": ["tests/test_metal_logic/msl_rescue_test.cpp", "runtime/graphics/metal/msl_preprocess.cpp",
                   "runtime/graphics/metal/msl_lexer.cpp"],
    "nfru_net": ["tests/test_metal_logic/nfru_net_test.cpp"],      # the neural frame generator's: its file,
    "nfru_queue": ["tests/test_metal_logic/nfru_queue_test.cpp"],  # and the order between the GPU and the NPU
    "one_piece": ["tests/test_metal_logic/one_piece_test.cpp"],
    "open_cmdbufs": ["tests/test_metal_logic/open_cmdbufs_test.cpp"],
    "particles": ["tests/test_metal_logic/particles_test.cpp"],
    "recent_functions": ["tests/test_metal_logic/recent_functions_test.cpp"],
    "pass_overlap": ["tests/test_metal_logic/pass_overlap_test.cpp"],
    "present_fit": ["tests/test_metal_logic/present_fit_test.cpp"],
    "present_pacing": ["tests/test_metal_logic/present_pacing_test.cpp"],
    "pso_wait": ["tests/test_metal_logic/pso_wait_test.cpp"],
    "queued_uploads": ["tests/test_metal_logic/queued_uploads_test.cpp"],
    "readback_run": ["tests/test_metal_logic/readback_run_test.cpp"],
    "mtl4_buffers": ["tests/test_metal_logic/mtl4_buffers_test.cpp"],
    "scene_rule": ["tests/test_metal_logic/scene_rule_test.cpp"],
    "second_view": ["tests/test_metal_logic/second_view_test.cpp"],
    "shaders_ahead": ["tests/test_metal_logic/shaders_ahead_test.cpp"],
    "shared_memory_regions": ["tests/test_metal_logic/shared_memory_regions_test.cpp"],
    "span_index": ["tests/test_metal_logic/span_index_test.cpp"],
    "spirv_undef": ["tests/test_metal_logic/spirv_undef_test.cpp"],
    "split_pass": ["tests/test_metal_logic/split_pass_test.cpp"],
    "staging_pool": ["tests/test_metal_logic/staging_pool_test.cpp"],
    "link_rule": ["tests/test_metal_logic/link_rule_test.cpp"],
    "vis_slots": ["tests/test_metal_logic/vis_slots_test.cpp"],
    "varying_link": ["tests/test_metal_logic/varying_link_test.cpp"],
    "patient_waits": ["tests/test_metal_logic/patient_waits_test.cpp"],  # the Vulkan context's
    "arm_rules": ["tests/test_metal_logic/arm_rules_test.cpp"],
    "gpu_profile": ["tests/test_metal_logic/gpu_profile_test.cpp"],
    "plain_float_mode": ["tests/test_metal_logic/plain_float_mode_test.cpp"],
    "device_readings": ["tests/test_metal_logic/device_readings_test.cpp"],
    "buffer_cover": ["tests/test_metal_logic/buffer_cover_test.cpp"],
    "xfer_ranges": ["tests/test_metal_logic/xfer_ranges_test.cpp"],
    "image_requirements": ["tests/test_metal_logic/image_requirements_test.cpp"],  # the Vulkan context's
}
# A folder for each checkout: tests of several worktrees may run at the same time.
OUT = "/tmp/mlr_metal_logic_test_" + hashlib.sha1(str(ROOT).lower().encode()).hexdigest()[:8]
KINDS = {"O2": "-O2", "asan": "-O1 -fsanitize=address,undefined", "tsan": "-O1 -fsanitize=thread"}
# WSL has little memory here, and a compiler of each takes some 300 MB; more when nothing else runs in it.
JOBS = int(os.environ.get("MLR_TEST_JOBS", "4"))


def wsl_path(p: Path) -> str:
    w = PureWindowsPath(p)
    return "/mnt/" + w.drive[0].lower() + "/" + "/".join(w.parts[1:])


def run_one(name: str, kind: str) -> tuple[int, bytes]:
    root = wsl_path(ROOT)
    srcs = " ".join(f"{root}/{s}" for s in TESTS[name])
    script = (f"set -e\nmkdir -p {OUT}\n"
              f"g++ -std=c++20 {KINDS[kind]} -Wall -Wextra -g -pthread -I{root}/runtime {srcs} -o {OUT}/{name}_{kind}\n"
              f"{OUT}/{name}_{kind} </dev/null\n")
    r = subprocess.run(["wsl", "-e", "bash", "-s"], input=script.encode(), stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return r.returncode, r.stdout


# A method of the render or compute encoder takes the encoder's state, which is not the object the message goes to
# (runtime/graphics/metal/metal_runtime_enc_state.hpp): it has to be registered through MLR_ENC_IMP, which reads the
# state from the object. A bare cast to IMP compiles all the same and hands the method the object, so no compiler finds
# it; this looks through the sources instead. Runs with every call of this script.
def encoder_methods_rule() -> list[str]:
    metal = ROOT / "runtime" / "graphics" / "metal"
    bare = re.compile(r"reinterpret_cast<\s*(?:objc::)?IMP\s*>\(\s*\+\[\]\(\s*(?:const\s+)?"
                      r"(?:MlrMTLRenderCommandEncoder|MlrMTLComputeCommandEncoder)\s*\*")
    on_class = re.compile(r"register_method\(\s*(g_cls_render_enc|g_cls_compute_enc|g_cls_renc|g_cls_cenc|m4_cls)\s*,")
    any_reg = re.compile(r"register_method\(")
    bad = []
    for p in sorted(metal.glob("metal_runtime*.inl")) + [metal / "metal_runtime.cpp"]:
        text = p.read_text(encoding="utf-8")
        for m in bare.finditer(text):
            bad.append(f"{p.name}:{text.count(chr(10), 0, m.start()) + 1}: a function of an encoder's state is cast to IMP "
                       "without MLR_ENC_IMP")
        for m in on_class.finditer(text):
            nxt = any_reg.search(text, m.end())
            rest = text[m.end():nxt.start() if nxt else len(text)]
            if "MLR_ENC_IMP(" in rest or rest.lstrip().startswith("name.c_str(), imp)"):  # the blit encoder's own methods
                continue
            bad.append(f"{p.name}:{text.count(chr(10), 0, m.start()) + 1}: a method of {m.group(1)} is registered without "
                       "MLR_ENC_IMP")
    return bad


def main() -> int:
    only = sys.argv[1:]
    unknown = [n for n in only if n not in TESTS]
    if unknown:
        print("no such test:", " ".join(unknown))
        return 2
    runs = [(name, kind) for name in TESTS if not only or name in only for kind in KINDS]
    failed = []
    for problem in encoder_methods_rule():
        print("encoder methods:", problem)
        failed.append("encoder methods rule")
    with concurrent.futures.ThreadPoolExecutor(JOBS) as pool:
        for (name, kind), (code, out) in zip(runs, pool.map(lambda r: run_one(*r), runs)):
            print(f"== {name} {kind}", flush=True)
            sys.stdout.buffer.write(out)
            sys.stdout.buffer.flush()
            if code:
                failed.append(f"{name} {kind} (exit code {code})")
    passed = len(runs) - len([f for f in failed if f != "encoder methods rule"])
    print(f"{passed} of {len(runs)} runs passed" + (f"; FAILED: {', '.join(dict.fromkeys(failed))}" if failed else ""))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
