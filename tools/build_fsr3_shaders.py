#!/usr/bin/env python3
"""Compiles AMD's FSR 3.1 passes (runtime/third_party/fsr3), and those of the neural frame generator, into the SPIR-V the
runtime embeds.

    python tools/build_fsr3_shaders.py

Four sets of passes, each written next to the runtime's other shaders (runtime/graphics/metal/shaders/):
  * the upscaler                    fsr3_<pass>.spv.inc,   fsr3_bindings.inc     (metal_runtime_mtlfx.inl, mtlfx::fsr3)
  * frame interpolation             fsr3fi_<pass>.spv.inc, fsr3fi_bindings.inc   (metal_runtime_mtlfx_fsrfg.inl)
  * optical flow (for the latter)   fsr3of_<pass>.spv.inc, fsr3of_bindings.inc   (the same file)
  * around the NFRU network         nfru_<pass>.spv.inc,   nfru_bindings.inc     (metal_runtime_mtlfx_nfru.inl)
A <pass>.spv.inc holds one pass as comma-separated SPIR-V words (the same form as glslc -mfmt=num). A *_bindings.inc
says what each pass binds, read back from its SPIR-V: {pass, binding, kind, "variable name"}. The runtime builds its set
layouts from these tables and maps the names (AMD's r_* / rw_* / cb* names) to its images, so a binding the optimizer
removed is simply not bound.

The shaders are AMD's, compiled with one fixed permutation per set (see the options) and 32-bit maths (FFX_HALF=0:
several passes have no 16-bit version, and the device then needs no float16 feature). Run it after changing anything in
runtime/third_party/fsr3 or runtime/third_party/nfru and commit the outputs. A name on the command line (fsr3, fsr3fi,
fsr3of, nfru) builds that set alone.
"""
from __future__ import annotations

import struct
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import toolchain  # noqa: E402

SRC = ROOT / "runtime" / "third_party" / "fsr3"
NFRU = ROOT / "runtime" / "third_party" / "nfru"
OUT = ROOT / "runtime" / "graphics" / "metal" / "shaders"

COMMON = ["-DFFX_GLSL=1", "-DFFX_GPU=1", "-DFFX_HALF=0",
          "-DFFX_SPD_NO_WAVE_OPERATIONS=1"]  # SPD through shared memory: no subgroup quad operations needed


@dataclass
class Pass:
    name: str                      # of the output: <prefix>_<name>.spv.inc
    source: str                    # file in runtime/third_party/fsr3/passes
    defines: list[str] = field(default_factory=list)


@dataclass
class Set:
    prefix: str                    # of the outputs
    include: str                   # AMD's folder under gpu/ (an include path next to gpu/ itself)
    options: list[str]
    passes: list[Pass]             # order = the pass numbers of the bindings table (the runtime's Pass enum)
    root: Path = SRC               # the folder of passes/ (and gpu/)


UPSCALER = Set(
    prefix="fsr3", include="fsr3upscaler",
    options=COMMON + [
        # MetalFX gives motion vectors at the input resolution, without jitter; the depth path is the reversed one (the
        # callbacks flip standard depth, specialization constant 0); the game's colour is linear HDR.
        "-DFFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS=1",
        "-DFFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS=0",
        "-DFFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH=1",
        "-DFFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT=1",
        "-DFFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE=0",  # reference Lanczos: no lookup texture
        "-DFFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING=1",            # accumulate -> RCAS pass -> output
        # AMD's base arguments (CMakeCompileFSR3UpscalerShaders.txt)
        "-DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF=0",
        "-DFFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF=0",
        "-DFFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF=1",
        "-DFFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF=0",
        "-DFFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE=2",
    ],
    # Order = dispatch order (ffx_fsr3upscaler.cpp, fsr3upscalerDispatch); then the permutation of accumulate that reads
    # the history through the device's cubic filter (VK_EXT_filter_cubic), for devices that have it; then Machlator's own
    # pass that makes what a frame reads of the two pyramids, in place of both.
    passes=[Pass(n, f"ffx_fsr3upscaler_{n}_pass.glsl") for n in (
        "prepare_inputs", "luma_pyramid", "shading_change_pyramid", "shading_change", "prepare_reactivity",
        "luma_instability", "accumulate", "rcas")]
    + [Pass("accumulate_cubic", "ffx_fsr3upscaler_accumulate_pass.glsl", ["-DFFX_FSR3UPSCALER_MLR_CUBIC_HISTORY=1"]),
       Pass("small_pyramid", "mlr_fsr3upscaler_small_pyramid_pass.glsl")],
)

# The generated frame is stored through an image of a fixed format (the callbacks' FFX_FRAMEINTERPOLATION_OUTPUT_FORMAT):
# the two passes that store it exist once for an 8-bit and once for a 16-bit float target.
_FI = "ffx_frameinterpolation_"
_RGBA8 = ["-DFFX_FRAMEINTERPOLATION_OUTPUT_FORMAT=rgba8"]
_RGBA16F = ["-DFFX_FRAMEINTERPOLATION_OUTPUT_FORMAT=rgba16f"]
FRAME_INTERPOLATION = Set(
    prefix="fsr3fi", include="frameinterpolation",
    options=COMMON + [
        # As the upscaler: motion vectors at render resolution, without jitter, reversed depth (standard depth is flipped
        # by the callbacks, specialization constant 0).
        "-DFFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS=1",
        "-DFFX_FRAMEINTERPOLATION_OPTION_JITTERED_MOTION_VECTORS=0",
        "-DFFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH=1",
    ],
    # Order = ffxFrameInterpolationPrepare (the first pass, at the upscaler's encode) and ffxFrameInterpolationDispatch
    # (ffx_frameinterpolation.cpp); then the 16-bit float permutations of the two passes that store the frame.
    passes=[
        Pass("reconstruct_and_dilate", _FI + "reconstruct_and_dilate_pass.glsl"),
        Pass("setup", _FI + "setup_pass.glsl"),
        Pass("reconstruct_previous_depth", _FI + "reconstruct_previous_depth_pass.glsl"),
        Pass("game_motion_vector_field", _FI + "game_motion_vector_field_pass.glsl"),
        Pass("game_vector_field_inpainting_pyramid", _FI + "compute_game_vector_field_inpainting_pyramid_pass.glsl"),
        Pass("optical_flow_vector_field", _FI + "optical_flow_vector_field_pass.glsl"),
        Pass("disocclusion_mask", _FI + "disocclusion_mask_pass.glsl"),
        Pass("interpolation", _FI + "pass.glsl", _RGBA8),
        Pass("inpainting_pyramid", _FI + "compute_inpainting_pyramid_pass.glsl"),
        Pass("inpainting", _FI + "inpainting_pass.glsl", _RGBA8),
        Pass("interpolation_f16", _FI + "pass.glsl", _RGBA16F),
        Pass("inpainting_f16", _FI + "inpainting_pass.glsl", _RGBA16F),
        Pass("hud_mask", "mlr_frameinterpolation_hud_mask_pass.glsl"),  # Machlator's own: before the interpolation
        Pass("own_motion", "mlr_frameinterpolation_own_motion_pass.glsl"),  # and the way of things without vectors,
        Pass("own_settle", "mlr_frameinterpolation_own_settle_pass.glsl"),  # after the optical flow, before the rest
    ],
)

_OF = "ffx_opticalflow_"
OPTICAL_FLOW = Set(
    prefix="fsr3of", include="opticalflow",
    options=COMMON + ["-DFFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT=0"],  # the transfer function is a constant of the passes
    # Order = ffx_opticalflow.cpp, dispatch(); the last three run once per pyramid level.
    passes=[
        Pass("prepare_luma", _OF + "prepare_luma_pass.glsl"),
        Pass("luminance_pyramid", _OF + "compute_luminance_pyramid_pass.glsl"),
        Pass("scd_histogram", _OF + "generate_scd_histogram_pass.glsl"),
        Pass("scd_divergence", _OF + "compute_scd_divergence_pass.glsl"),
        Pass("search", _OF + "compute_optical_flow_advanced_pass_v5.glsl"),
        Pass("filter", _OF + "filter_optical_flow_pass_v5.glsl"),
        Pass("scale", _OF + "scale_optical_flow_advanced_pass_v5.glsl"),
    ],
)

# Machlator's own passes after Arm's published Python (runtime/third_party/nfru/README.md): the camera and the two vector
# fields at the time of the generated frame, the network's input, and the picture from its answer. The optical flow and the mask
# of the interface are the sets' above.
NEURAL = Set(
    prefix="nfru", include="", options=[], root=NFRU,
    passes=[
        Pass("camera", "nfru_camera.glsl"),
        Pass("warp_motion", "nfru_warp_motion.glsl"),
        Pass("warp_flow", "nfru_warp_flow.glsl"),
        Pass("fill_motion", "nfru_fill.glsl", ["-DNF_FILL_FLOW=0"]),
        Pass("fill_flow", "nfru_fill.glsl", ["-DNF_FILL_FLOW=1"]),
        Pass("prepare", "nfru_prepare.glsl"),
        Pass("blend", "nfru_blend.glsl", ["-DNF_OUTPUT_FORMAT=rgba8"]),
        Pass("blend_f16", "nfru_blend.glsl", ["-DNF_OUTPUT_FORMAT=rgba16f"]),
    ],
)

SETS = [UPSCALER, FRAME_INTERPOLATION, OPTICAL_FLOW, NEURAL]

# SPIR-V opcodes / enums used by the reflection below.
OP_NAME, OP_DECORATE, OP_VARIABLE, OP_TYPE_POINTER = 5, 71, 59, 32
OP_TYPE_IMAGE, OP_TYPE_SAMPLER, OP_TYPE_STRUCT = 25, 26, 30
DEC_BUFFER_BLOCK, DEC_BINDING, DEC_SET = 3, 33, 34
SC_UNIFORM_CONSTANT, SC_UNIFORM, SC_STORAGE_BUFFER = 0, 2, 12


def reflect(words: list[int]) -> list[tuple[int, str, str]]:
    """(binding, kind, name) of every descriptor of set 0: kind is Sampled / Storage / Sampler / Uniform / Buffer."""
    names, binding, dset, types, ptrs, variables, buffer_blocks = {}, {}, {}, {}, {}, [], set()
    i = 5
    while i < len(words):
        op, n = words[i] & 0xFFFF, words[i] >> 16
        a = words[i + 1:i + n]
        if op == OP_NAME:
            raw = struct.pack(f"<{len(a) - 1}I", *a[1:])
            names[a[0]] = raw.split(b"\0", 1)[0].decode()
        elif op == OP_DECORATE and a[1] == DEC_BINDING:
            binding[a[0]] = a[2]
        elif op == OP_DECORATE and a[1] == DEC_SET:
            dset[a[0]] = a[2]
        elif op == OP_DECORATE and a[1] == DEC_BUFFER_BLOCK:
            buffer_blocks.add(a[0])
        elif op == OP_TYPE_IMAGE:
            types[a[0]] = "Storage" if a[6] == 2 else "Sampled"
        elif op == OP_TYPE_SAMPLER:
            types[a[0]] = "Sampler"
        elif op == OP_TYPE_STRUCT:
            types[a[0]] = "Uniform"
        elif op == OP_TYPE_POINTER:
            ptrs[a[0]] = a[2]
        elif op == OP_VARIABLE and a[2] in (SC_UNIFORM_CONSTANT, SC_UNIFORM, SC_STORAGE_BUFFER):
            variables.append((a[1], a[0], a[2]))
        i += n
    out = []
    for var, ptr_type, storage_class in variables:
        if var not in binding:
            continue
        if dset.get(var, 0) != 0:
            raise SystemExit(f"descriptor set {dset[var]} is not supported ({names.get(var)})")
        pointee = ptrs.get(ptr_type)
        kind = types.get(pointee)
        if kind is None:
            raise SystemExit(f"unknown descriptor type of {names.get(var)}")
        # A storage buffer: its own storage class (SPIR-V 1.3) or a BufferBlock struct in the Uniform class (1.0).
        if storage_class == SC_STORAGE_BUFFER or pointee in buffer_blocks:
            kind = "Buffer"
        out.append((binding[var], kind, names.get(var, f"id{var}")))
    return sorted(out)


def strip_debug(words: list[int]) -> list[int]:
    """The module without its debug instructions (it is compiled with -g only so that reflect() sees the names)."""
    debug_ops = {2, 3, 4, 5, 6, 7, 8, 317, 330}  # OpSource*, OpName, OpMemberName, OpString, OpLine, OpNoLine, ...
    out, i = words[:5], 5
    while i < len(words):
        n = words[i] >> 16
        if (words[i] & 0xFFFF) not in debug_ops:
            out += words[i:i + n]
        i += n
    return out


def spv_inc(words: list[int]) -> str:
    lines = [",".join(f"0x{w:08x}" for w in words[j:j + 4]) for j in range(0, len(words), 4)]
    return ",\n".join(lines) + "\n"


def build(glslc: Path, s: Set, tmp: Path) -> None:
    table = [f"// Generated by tools/build_fsr3_shaders.py from {s.root.relative_to(ROOT).as_posix()}: {{pass, binding, kind, name}}."]
    include = [f"-I{s.root / 'gpu'}", f"-I{s.root / 'gpu' / s.include}"] if s.include else []
    for p, ps in enumerate(s.passes):
        src = s.root / "passes" / ps.source
        spv = tmp / f"{s.prefix}_{ps.name}.spv"
        subprocess.run([str(glslc), "-fshader-stage=compute", "--target-env=vulkan1.1", "-O", "-g", *s.options,
                        *ps.defines, *include, str(src), "-o", str(spv)],
                       check=True)
        data = spv.read_bytes()
        words = list(struct.unpack(f"<{len(data) // 4}I", data))
        binds = reflect(words)
        words = strip_debug(words)
        (OUT / f"{s.prefix}_{ps.name}.spv.inc").write_text(spv_inc(words), encoding="ascii", newline="\n")
        table += [f"{{{p}, {b}, k{kind}, \"{var}\"}}," for b, kind, var in binds]
        print(f"{s.prefix} {ps.name}: {len(words) * 4} bytes, bindings " + ", ".join(f"{b}:{var}" for b, _, var in binds))
    (OUT / f"{s.prefix}_bindings.inc").write_text("\n".join(table) + "\n", encoding="ascii", newline="\n")


def main() -> int:
    glslc = toolchain.find().shader_tool("glslc")
    with tempfile.TemporaryDirectory() as tmp:
        for s in SETS:
            if len(sys.argv) < 2 or s.prefix in sys.argv[1:]:
                build(glslc, s, Path(tmp))
    return 0


if __name__ == "__main__":
    sys.exit(main())
