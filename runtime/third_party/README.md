# runtime/third_party: code from other projects

The project rule is to write the runtime from scratch and not to pull in heavy dependencies.
This folder holds the exceptions, made at the project owner's explicit request: LSFG frame generation and the FSR 4 Lite
engine (its section is below). To keep the first one contained, the LSFG code:

- is built into a **separate** library, `libmlr_lsfg.so` (target `mlr_lsfg` in `android-app/CMakeLists.txt`,
  `build_lsfg` in `tools/build_apk.py`);
- is **not linked** with `libmachlator.so`. The runtime opens it with `dlopen` only when the launcher has passed the path
  of a `Lossless.dll` (`runtime/graphics/framegen/lsfg_host.cpp`), and talks to it only through the C functions
  `lsfgb_*` (`lsfg/lsfg_bridge.h`);
- contains no Lossless Scaling shaders. They are read from the user's own `Lossless.dll` (Steam, app 993090), which
  is in neither the repository nor the APK.

| Folder | What it is | Where it comes from | Licence |
|---|---|---|---|
| `lsfg/` | The frame-generation engine: the LSFG 3.1 shader chain (alpha / beta / gamma / delta / generate), the pacer, the `Lossless.dll` parser, the shader cache | An Android port of lsfg-vk by way of Eden and WinNative (the exact origin: `THIRD_PARTY_NOTICES.md`, "LSFG frame-generation engine"), taken from the project owner's nx2android port (`dm/third_party/lsfg`) | **GPL-3.0** (`lsfg/LICENSE`) |
| `dxbc/` | DXVK's DXBC → SPIR-V translator (v2.6.2, split out into a standalone library) | The same port (`dm/third_party/dxbc`) | zlib (`dxbc/LICENSE.md`) |
| `fsr3/` | AMD FSR 3.1 shaders (GLSL): the upscaler (the "FSR 3.1" choice of the game's MetalFX upscaler), frame interpolation and optical flow (the "FSR 3.1" frame generation). Shaders only: `tools/build_fsr3_shaders.py` compiles them to SPIR-V (`runtime/graphics/metal/shaders/fsr3_*.spv.inc`, `fsr3fi_*.spv.inc`, `fsr3of_*.spv.inc`), which is compiled into `libmachlator.so`; the host code is our own (`metal_runtime_mtlfx.inl`, `mtlfx::fsr3`; `metal_runtime_mtlfx_fsrfg.inl`, `mtlfx::fsrfg`) | AMD FidelityFX SDK 1.1.4 (FSR 3.1.4), `sdk/include/FidelityFX/gpu` and `sdk/src/backends/vk/shaders/{fsr3upscaler,frameinterpolation,opticalflow}` | MIT (`fsr3/LICENSE.txt`) |
| `fsr4lite/` | The FSR 4 Lite engine: AMD's FSR 4.1.2 INT8 network as Vulkan compute passes, and the same network on Qualcomm's NPU through QNN (the "FSR 4 Lite" choice of the game's MetalFX upscaler) | `michaelisomer-cyber/Winlator-NeuralScale`, commit `6d102e3386093368311ae5a1592a44b04d535591`; `fsr4lite/data/`: AMD's shaders (SPIR-V) and weights | engine **GPL-3.0** (`fsr4lite/LICENSE`), AMD's data MIT (`fsr4lite/AMD-FidelityFX-SDK-MIT.txt`) |
| `nfru/` | The passes around the NFRU network (the "NFRU" frame generation): `tools/build_fsr3_shaders.py` compiles them to SPIR-V (`nfru_*.spv.inc`), which is compiled into `libmachlator.so`. The network itself is not here (`nfru/README.md`) | Our own GLSL, written after the Python of Arm's Neural Graphics Model Gym | Apache-2.0 (`nfru/LICENSE.txt`) |
| `sqlite3/` | SQLite 3.50.4 (amalgamation), built as `libmlr_sqlite3.so`: macOS's `/usr/lib/libsqlite3.dylib` for the games that use it (`sqlite3/README.md`) | sqlite.org, by way of the npm package better-sqlite3 12.4.1 | public domain |
| `aarchx/` | The x86_64 → ARM64 translation core of AArchX as a part of our process (`include/ocerz/mlr.h`, `src/mlr_{vm,mem,host}.c`), built as `libocerz.so` (`build_aarchx` in `tools/build_apk.py`): the code of a game whose Mac program is x86_64 only is translated while it runs, on the same loader and runtime as the games for Apple silicon (`runtime/x86/`). `src/{vm,mem,loader,stack,blocks,android_bridge,android_dylib,android_imports,android_objc,android_run,android_syscall}.c` belong to the standalone program and are not built | AArchX (<https://github.com/mont127/AArchX>), its Android port, with our changes | **LGPL-2.1-or-later** (`aarchx/LICENSE`) |

FSR 4 Lite is kept apart in the same way: its own library `libmlr_fsr4lite.so` (target `mlr_fsr4lite`, `build_fsr4lite`),
opened by `runtime/graphics/fsr4lite/fsr4lite_host.cpp` with `dlopen` when the player chooses it, called only through the
C functions of `fsr4lite/fsr4lite_bridge.h`. Qualcomm's QNN libraries are in neither the repository nor the APK: the
player downloads them on the launcher's Components page (`NpuFiles.kt`) or installs a set from a file (`NpuPacks.kt`).

## Changes from the original sources

- `lsfg/lsfg_bridge.h`, `lsfg/lsfg_bridge.cpp`: rewritten for Machlator.
  - `lsfgb_start(dll, cache)` is given its paths explicitly. The original looked for `Lossless.dll` in the data
    folder.
  - `lsfgb_generate` takes a target index, so several generated frames fit in one command buffer.
  - `lsfgb_set_log` sets a receiver for log lines.
  - Translator exceptions are caught.
  - The "Vulkan 1.1 through extensions" path is off: the host only enables the needed features on 1.2+.
- `lsfg/lsfg_settle.hpp`, `lsfg/lsfg_settle.cpp`, `lsfg/settle/*.comp` (2026-12-26): ours, new. Two passes over the frame
  LSFG generated: the tiles in which the two real frames do not agree along LSFG's motion are drawn again
  (`settle/settle_ways.comp`). `tools/build_lsfg_settle.py` compiles them. They hook into `lsfg_chain.*`,
  `lsfg_generate.*` (the last barrier apart), `lsfg_common.*` (a pass from SPIR-V in the library) and `lsfg_engine.*`.
- `lsfg/lsfg_log_redirect.h`: new. It is force-included into every file in `lsfg/` and sends `__android_log_print`
  to the runtime's log (tags `MLR_FG/<engine tag>`).
- `lsfg/lsfg_bridge.cpp` also has `#undef __android_log_print` after its includes, so its own logcat fallback is the
  real function and not the redirect (which would call itself).
- All of `dxbc/` is unchanged, only a `.gitignore` was removed from it. Smaller changes to the other files in `lsfg/` are in
  this repository's history.
- `fsr4lite/` (2026-12-19): only the Lite engine and its NPU part are taken. `fsr4lite_bridge.*` and `fsr4lite_port.h` are
  ours. In the engine: it is called with the game's images and records into the runtime's command buffer instead of
  being a Vulkan layer's pass; any output size (AMD's shaders take theirs from push data, rounded to four pixels);
  reversed and standard depth; it works without `VK_KHR_compute_shader_derivatives`; the QNN libraries come from a folder
  it is given; a failing NPU hands the network back to the GPU; messages go to the runtime's log. The NPU's picture, ready one
  frame late, is moved to the current frame by the game's motion vectors (`late_picture.comp`, ours, GPL-3.0; its SPIR-V is
  `data/late_picture.spv`; since 2026-12-26 ground beside the feet of a character is known as uncovered too, and what the current
  frame has nothing like around the pixel is not taken over: things without vectors of their own came out twice), and it is
  weighed with the exposure of its own frame (2026-12-23).
  Since 2026-12-26 the NPU part (`fsr4_qnn.*`) holds more than one network: the frame generator's (`npunet_*` in
  `fsr4lite_bridge.h`, `runtime/graphics/nfru/`) runs before FSR 4 Lite's where both want the NPU, a run of one no longer waits
  for a lock of the other, and the NPU is kept at its fastest while either asks for it.
  `tests/test_fsr4lite/` checks the picture on a PC.
- `fsr3/`: only shader files are taken (the GLSL ones of the upscaler, frame interpolation and optical flow; no HLSL,
  no debug view pass, no host library). Frame interpolation and optical flow (2026-12-08), changes marked "Machlator":
  - `fsr3/gpu/frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h`: the game's depth and motion vectors are
    `texture2DArray`, read with coordinates clamped to the render size; standard depth is flipped by specialization
    constant 0; non-finite motion becomes 0; the sampler moved from binding 1000 to 20; the output image has a fixed
    format (`FFX_FRAMEINTERPOLATION_OUTPUT_FORMAT`: rgba8 or rgba16f, one permutation of the two storing passes each)
    instead of AMD's unformatted one; its three accessors swap red and blue when the constant buffer's spare word
    (AMD's `_pad1`) is set, for a frame that is then copied as raw bytes into a BGRA texture; the distortion field is
    read only where specialization constant 1 says there is one (2026-12-16); accessors of the interface mask
    (`r_mlr_hud_mask`, `rw_mlr_hud_mask`: `r8`, kept across frames; 2026-12-16);
  - `fsr3/passes/mlr_frameinterpolation_hud_mask_pass.glsl` is not AMD's but ours (MIT; 2026-12-16): for a frame that can
    only be had with its interface in it, it marks the pixels that stand still while the game's motion vectors say the
    scene there moves; since 2026-12-26 only beside a line that stands still too, so not the even inside of a thing that goes
    its own way;
  - `fsr3/passes/mlr_frameinterpolation_own_motion_pass.glsl` and `mlr_frameinterpolation_own_settle_pass.glsl` are ours too
    (MIT; 2026-12-26): things that leave neither depth nor motion vectors (glass, a glow, smoke) get the vector they really
    go by, found by comparing the two frames, before AMD's passes read the vectors;
  - `fsr3/gpu/frameinterpolation/ffx_frameinterpolation_common.h`, `ffx_frameinterpolation.h`,
    `ffx_frameinterpolation_inpainting.h`, `fsr3/passes/ffx_frameinterpolation_pass.glsl` and
    `ffx_frameinterpolation_inpainting_pass.glsl` (2026-12-16): with the flag
    `FFX_FRAMEINTERPOLATION_DISPATCH_MLR_HUD_MASK` in `dispatchFlags` the marked pixels keep the current frame's colour,
    and neither the interpolation nor the inpainting takes the scene's colour from them (in place of an earlier guard);
    since 2026-12-26 a place marked in one of the two frames takes the other frame's colour only if that frame shows the
    place (neither hidden nor off the screen), and is left to the inpainting otherwise;
  - `fsr3/gpu/frameinterpolation/ffx_frameinterpolation_inpainting.h`: with a frame without the interface
    (`HUDLess`) a translucent interface is put over the generated scene by the share of the scene seen through it;
  - `fsr3/gpu/opticalflow/ffx_opticalflow_compute_optical_flow_v5.h` and
    `fsr3/passes/ffx_opticalflow_compute_optical_flow_advanced_pass_v5.glsl`: `BlockSad64` and
    `SadMapMinReduction256` reduce over the work group through one shared word and atomics instead of subgroup (wave)
    operations (AMD's code is right only where a subgroup holds 32 or 64 invocations; phones differ), and the pass no
    longer defines `FFX_WAVE` or requires `GL_KHR_shader_subgroup_basic`;
  - `fsr3/gpu/frameinterpolation/ffx_frameinterpolation.h` (2026-12-16): `SampleTextureBilinear` is one sample through the
    linear sampler instead of four texel reads;
  - `fsr3/gpu/opticalflow/ffx_opticalflow_callbacks_glsl.h` and `ffx_opticalflow_prepare_luma.h` (2026-12-16): when the
    flow's size is below the frame's (the runtime's half-size motion search), the luma is the mean of 2x2 frame pixels;
  - (2026-12-24) the same frames to the last bit with fewer reads, writes and barriers: gathers through a sampler of ours
    (`s_PointClamp`, both callback headers) in `ffx_frameinterpolation_reconstruct_dilated_velocity_and_previous_depth.h`,
    `ffx_frameinterpolation_disocclusion_mask.h`, `ffx_frameinterpolation_common.h` and the block search;
    `ffx_frameinterpolation_setup.h` and its pass clear only what a later pass reads; the block search
    (`ffx_opticalflow_compute_optical_flow_v5.h`) shares one entry per block and needs 9 barriers a group instead of 20.

  The upscaler's changed files are `fsr3/gpu/fsr3upscaler/ffx_fsr3upscaler_callbacks_glsl.h` and, for the last three
  points, `ffx_fsr3upscaler_reproject.h`, `ffx_fsr3upscaler_upsample.h` and `ffx_fsr3upscaler_prepare_reactivity.h` with its
  pass (changes marked "Machlator"):
  - colour, depth and motion vectors are `texture2DArray` (the game's textures only have 2D-array views), read with
    coordinates clamped to the render size;
  - standard (non-reversed) depth is flipped by specialization constant 0;
  - NaN/Inf in colour and motion vectors become 0, and colour is clamped to 65000;
  - the output is an `image2DArray`, written only inside the output size;
  - the two samplers moved from bindings 1000/1001 to 13/14;
  - the luma history is declared `rgba16f`, which matches its allocation;
  - (2026-12-16) the game's exposure and reactive mask are `texture2DArray` as well; a missing or unusable exposure counts
    as 1, and the value is multiplied by a new last word of the constant buffer (1 / pre-exposure); the reactive and the composition mask are read only where specialization constants 1 and 2 say the game gives
    them; the NaN/Inf test of the colour is one comparison;
  - (2026-12-16) with `FFX_FSR3UPSCALER_MLR_CUBIC_HISTORY` (the pass `accumulate_cubic`) the history is read by one sample
    through the device's cubic filter (`VK_EXT_filter_cubic`, sampler at binding 15) at a slightly moved position instead of
    sixteen texel reads with Lanczos weights; the clamp to the four nearest texels stays;
  - (2026-12-23) specialization constant 3: the upsampling and its clipping box take five samples of the input (the nearest
    texel and its four neighbours) instead of the 3x3;
  - (2026-12-23) `prepare_reactivity` reads the game's motion vectors as well (binding 15): where a pixel's own vector and
    the dilated one lie half an input pixel or more apart (the outline of an object that moves on its own) the pixel
    counts as disoccluded.
  - (2026-12-24) the same pictures to the last bit with fewer reads: `prepare_inputs` (`ffx_fsr3upscaler_prepare_inputs.h`)
    and `prepare_reactivity` take the 3x3 of depth and luma and the four previous depths by gathers through AMD's
    `s_PointClamp`; `rcas` (`ffx_fsr3upscaler_rcas.h`) sharpens four neighbouring pixels in a thread, which share their
    reads, instead of four that lie eight apart;
  - `fsr3/gpu/fsr3upscaler/mlr_fsr3upscaler_small_pyramid.h` and `fsr3/passes/mlr_fsr3upscaler_small_pyramid_pass.glsl` are
    not AMD's but ours (MIT; 2026-12-24): one pass that makes the four images a frame reads of `luma_pyramid` and
    `shading_change_pyramid`, in place of both (AMD's `luma_pyramid` still runs for automatic exposure).

## What this means for the licence

The LSFG and FSR 4 Lite engines are under GPL-3.0. The APK built by `tools/build_apk.py` contains `libmlr_lsfg.so` and
`libmlr_fsr4lite.so`, so anyone who distributes that APK must meet the GPL-3.0 terms for these libraries:

- **licence text:** it travels inside the APK, in `assets/licenses/GPL-3.0.txt`;
- **corresponding source:** the libraries' complete source, and the script that builds them, are in this repository.

The rest of the project is MIT-licensed. MIT is compatible with GPL-3.0, so if the APK as a whole is treated as one
combined work, it can be distributed under GPL-3.0 terms, and the MIT parts stay usable under MIT on their own.

To distribute an APK without GPL code, leave the libraries out: remove the `build_lsfg` and `build_fsr4lite` calls from
`tools/build_apk.py`. Without the second one the "FSR 4 Lite" choice runs FSR 3.1 and says so. Without the first one the runtime writes `dlopen(libmlr_lsfg.so) failed` to the log and keeps working, without
LSFG frame generation (the game's MetalFX frame generation keeps its own generators, all but the LSFG one).

`THIRD_PARTY_NOTICES.md` in the repository root lists every third-party component.
