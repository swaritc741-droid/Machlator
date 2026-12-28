#!/usr/bin/env python3
"""tools/translator_id.py: which of the three numbers a change of which file moves. A number that does not move when it should
serves shaders of an old translator from the cache."""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import translator_id as t  # noqa: E402

files = t.sources()
before = t.translator_ids(files)
failed = 0


def check(name: str, want: tuple[bool, bool], edit=lambda b: b + b"\n// changed\n") -> None:
    global failed
    after = t.translator_ids({**files, name: edit(files[name])})
    moved = (after[0] != before[0], after[1] != before[1])
    ok = moved == want
    failed += not ok
    print(f"{'ok' if ok else 'FAILED'}: {name}: SPIR-V {'moves' if moved[0] else 'stays'}, Metal source {'moves' if moved[1] else 'stays'}")


for n in ("msl_lexer.cpp", "msl_parser.cpp", "msl_parser.hpp", "msl_nodes.hpp", "msl_preprocess.cpp", "msl_to_air.cpp", "msl_mesh.inl",
          "msl_matrix.inl", "msl_reflection.inl"):
    check(n, (False, True))
for n in ("air_lower.cpp", "air_decode.cpp", "air_lower_textures.cpp", "air_cfg_struct.cpp"):
    check(n, (True, False))
for n in ("msl_to_air.hpp", "air_module.hpp", "air_layout.cpp", "metal_shaders.cpp", "metal_shaders.hpp", "constexpr_sampler.cpp"):
    check(n, (True, True))
# The lines for high buffer addresses count nowhere, and none of them is left in what is counted.
inside = sum(t.split_marked((t.METAL / n).read_bytes(), n, "MLR_ADDR")[1].count(b"\n") for n in files)
counted = [n for n in files if b"MLR_ADDR_BEGIN" in files[n] or b"set_high_buffer_addresses" in files[n]]
print(f"{'FAILED' if counted or not inside else 'ok'}: {inside} lines for high buffer addresses are left out {counted or ''}")
failed += bool(counted) or not inside
# Nor do the lines that mend functions which came out wrong before.
mended = sum(t.split_marked((t.METAL / n).read_bytes(), n, "MLR_MENDS")[1].count(b"\n") for n in files)
counted = [n for n in files if b"MLR_MENDS_BEGIN" in files[n]]
print(f"{'FAILED' if counted else 'ok'}: {mended} lines that mend wrong functions are left out {counted or ''}")
failed += bool(counted)
# Nor those for kernels that fetch their vertices.
fetching = sum(t.split_marked((t.METAL / n).read_bytes(), n, "MLR_STAGE_IN")[1].count(b"\n") for n in files)
counted = [n for n in files if b"MLR_STAGE_IN_BEGIN" in files[n] or b"kStageInForm" in files[n]]
print(f"{'FAILED' if counted or not fetching else 'ok'}: {fetching} lines for kernels with [[stage_in]] are left out {counted or ''}")
failed += bool(counted) or not fetching
# The runtime's own files are there, and no file that counts is made of one of them.
gone = [n for n in t.RUNTIME_ONLY if not (t.METAL / n).is_file()]
used = [n for n in files if any(m.decode() in t.RUNTIME_ONLY for m in t.INCLUDE.findall(files[n]))]
print(f"{'FAILED' if gone or used else 'ok'}: files of the runtime alone do not count {gone or ''} {used or ''}")
failed += bool(gone or used)
everything = t.general_files(files) | t.msl_files(files)
left_out = sorted(n for n in files if n not in everything)
print(f"{'FAILED' if left_out else 'ok'}: no file is in neither number {left_out or ''}")
failed += bool(left_out)
print(f"{failed} FAILED" if failed else "all passed")
sys.exit(1 if failed else 0)
