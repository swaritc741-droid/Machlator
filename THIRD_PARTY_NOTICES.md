# Third-party notices

Machlator's own code is under the MIT licence (`LICENSE`). This file lists third-party code that is part of the
repository or the APK, its licence, and where it is used.

The APK contains the LSFG frame-generation engine, the FSR 4 Lite engine and GNU's C++ library, which are under the GPL-3.0. The APK as a whole is therefore
distributed under the terms of the GPL-3.0 (`GPL-3.0.txt` below); the licences of the other components allow that.
Its source is the Machlator repository at the tag of the release, <https://github.com/K1rAQu/Machlator>, built with
`tools/build_apk.py`. Machlator's own code stays available under the MIT licence on its own.

The APK carries these texts under `assets/licenses/`:

| File in the APK | Source in the repository / build |
|---|---|
| `LICENSE.txt` | `LICENSE` |
| `THIRD_PARTY_NOTICES.md` | this file |
| `GPL-3.0.txt` | `runtime/third_party/lsfg/LICENSE` |
| `GCC-RUNTIME-EXCEPTION-3.1.txt` | `runtime/x86/gnu_cxx/COPYING.RUNTIME` |
| `AArchX-LGPL-2.1.txt` | `runtime/third_party/aarchx/LICENSE` |
| `DXVK-zlib.txt` | `runtime/third_party/dxbc/LICENSE.md` |
| `AMD-FidelityFX-MIT.txt` | `runtime/third_party/fsr3/LICENSE.txt` |
| `AMD-FidelityFX-SDK-MIT.txt` | `runtime/third_party/fsr4lite/AMD-FidelityFX-SDK-MIT.txt` |
| `Kotlin-Apache-2.0.txt`, `Kotlin-NOTICE.txt` | `license/LICENSE.txt` and `license/NOTICE.txt` of the Kotlin compiler used for the build; the first is also the text of the Apache License for the other components under it |
| `Steam-LIBRARIES.txt`, `Steam-*.txt` | the list in `tools/steam_libs.py` (`NOTICE`) and the licence / notice files found inside those libraries |

Not part of this project, and never in the repository or the APK: the files of any game, the `Lossless.dll` of
Lossless Scaling, Valve's Steam client, Qualcomm's QNN runtime, Arm's NFRU network, and any GPU driver the user installs. The
user supplies these (the Steam client is downloaded on the phone from Valve's servers; the QNN runtime, with which FSR 4 Lite
and NFRU use the phone's NPU, from Maven Central, where Qualcomm publishes it under the Qualcomm AI Hub Model License, once the
user has accepted that licence; the NFRU network from Arm's page on Hugging Face, under the Arm AI Model Community License, in
the same way). There is no Apple code either: the Metal, MetalFX, Objective-C
runtime and Darwin interfaces that the runtime provides are written from scratch.

## Summary

| Component | Licence | Where | In the APK |
|---|---|---|---|
| LSFG frame-generation engine | GPL-3.0 | `runtime/third_party/lsfg/` | yes, as the separate `libmlr_lsfg.so` |
| AArchX (x86_64 → ARM64 translator, Android port) | **LGPL-2.1-or-later** | `runtime/third_party/aarchx/` | yes, as the separate `libocerz.so` |
| GNU's C++ library, libstdc++ (GCC 15.2.0), as a Mac library for games built for Intel Macs | GPL-3.0 with the GCC Runtime Library Exception 3.1 | `android-app/src/main/assets/x86/libstdc++.6.dylib`, made by `tools/build_gnu_cxx.py` | yes, as `assets/x86/libstdc++.6.dylib` |
| DXVK DXBC → SPIR-V translator 2.6.2 | zlib | `runtime/third_party/dxbc/` | yes, inside `libmlr_lsfg.so` |
| Khronos SPIR-V headers (`spirv.hpp`, `GLSL.std.450.h`) | Khronos (MIT-style) | `runtime/third_party/dxbc/include/spirv/thirdparty/` | compiled in |
| AMD FidelityFX Super Resolution 1 (EASU, RCAS) | MIT | `runtime/graphics/metal/shaders/mtlfx_rcas.comp`, `fsr1_easu.frag`, `fsr1_rcas.frag` | yes, as SPIR-V inside `libmachlator.so` |
| Qualcomm Snapdragon Game Super Resolution 1 and 2 | BSD-3-Clause | `runtime/graphics/metal/shaders/sgsr1.frag`, `sgsr2_convert.comp`, `sgsr2_upscale.comp` | yes, as SPIR-V inside `libmachlator.so` |
| AMD FidelityFX Super Resolution 3.1: upscaler, frame interpolation, optical flow (FidelityFX SDK 1.1.4) | MIT | `runtime/third_party/fsr3/` | yes, as SPIR-V inside `libmachlator.so` |
| FSR 4 Lite engine (AMD FSR 4.1.2 INT8 on mobile GPUs and the Hexagon NPU) | GPL-3.0; AMD's shaders and weights MIT | `runtime/third_party/fsr4lite/` | yes, as the separate `libmlr_fsr4lite.so` |
| Passes around Arm's NFRU network, written after Arm's Neural Graphics Model Gym | Apache-2.0 | `runtime/third_party/nfru/` | yes, as SPIR-V inside `libmachlator.so`; the network itself is not |
| AMD FidelityFX API headers (`ffx_api.h`, `ffx_api_types.h`, `ffx_upscale.h`) | MIT | `runtime/third_party/ffx_api/` (licence in `LICENSE.md` there) | no: headers only, to call Vela's FSR 4 provider, which is loaded at run time and is not part of this repository |
| Kotlin standard library | Apache-2.0 | dexed from the Kotlin compiler distribution | yes, in `classes.dex` |
| Libraries of the launcher's Steam client: JavaSteam and what it needs at run time (see below) | MIT, BSD, Apache-2.0 | downloaded from Maven Central by `tools/steam_libs.py`; not in the repository | yes, in `classes.dex`; zstd-jni also as `libzstd-jni-*.so` |
| LLVM libc++ / libc++abi (Android NDK) | Apache-2.0 WITH LLVM-exception | statically linked | yes, in every `.so` |
| CyPort (Thijs2004/CyPort) | MIT | reference and specification; see below | no code |
| [libadrenotools](https://github.com/bylaws/libadrenotools), [liblinkernsbypass](https://github.com/bylaws/liblinkernsbypass) | BSD-2-Clause | the loader of custom Vulkan drivers (`runtime/graphics/vulkan/vk_driver_loader.cpp`) follows their method and takes their driver packages (a `.zip` with `meta.json`) | no code: an implementation of our own |
| Mesa BPTC tables (BC6H / BC7 partitions, anchors, modes) | MIT | `runtime/graphics/metal/shaders/bcn_decode_tables.glsl` | yes, as SPIR-V inside `libmachlator.so` |
| Mesa: Zink, EGL, the GL core (with libdrm linked in) | MIT, BSL-1.0 | built from Mesa's signed release tarball in [Machlator-Zink](https://github.com/K1rAQu/Machlator-Zink), with the patches there; the release used is named in `tools/zink_libs.py`; see below | yes, as `libEGL_mesa.so` and `libgallium-*.so` |
| Android NDK interfaces (AAudio, media, native_window, log) | Apache-2.0 | `linux/compat/`: declarations of the part the runtime uses, with the NDK's values; implemented by `linux/host/android_*.cpp` | no; Linux build only |
| LLVM libc++ / libc++abi / libunwind 18.1.8, built with the NDK's `__ndk1` namespace | Apache-2.0 WITH LLVM-exception | `linux/docker/Dockerfile`, statically linked | no; in the Linux `machlator` executable |
| FFmpeg 8.0.1: libavformat, libavcodec, libavutil, libswresample, libswscale (decoders only) | LGPL-2.1-or-later | built by `linux/docker/Dockerfile` from the release tarball; see below | no; shared libraries in the Linux package's `lib/` |

---

## LSFG frame-generation engine: GPL-3.0

- Where: `runtime/third_party/lsfg/`. It is built into its own library, `libmlr_lsfg.so`. The runtime (`libmachlator.so`)
  does not link against it. It loads the library with `dlopen` only when the user has chosen a `Lossless.dll`, and
  talks to it only through the C functions in `lsfg_bridge.h`.
- Origin: taken from Bannerlator (<https://github.com/The412Banner/bannerlator>, GPL-3.0,
  `app/src/main/cpp/winlator/lsfg`), which ported it from WinNative; the port is credited to Camille LaVey / the Eden
  Emulator Project and follows lsfg-vk. `runtime/third_party/README.md` lists the changes made here.
- Licence: GNU General Public License, version 3. The full text is in `runtime/third_party/lsfg/LICENSE`,
  and in the APK as `assets/licenses/GPL-3.0.txt`.
- Source: the complete source of `libmlr_lsfg.so`, and the build script that produces it (`tools/build_apk.py`,
  `build_lsfg`), are in this repository.
- The Lossless Scaling shaders are not included. They are read at run time from the user's own copy of `Lossless.dll`
  (Lossless Scaling on Steam, app 993090).

## DXVK DXBC → SPIR-V translator: zlib

- Where: `runtime/third_party/dxbc/`. This is DXVK's shader translator (v2.6.2), split out into a standalone library
  (the repository it was taken from says: "This GitHub repo hosts the files for running DXVK's shader translation
  independently of DXVK"). The LSFG engine uses it to translate the shaders in `Lossless.dll`.
- Original project: DXVK, <https://github.com/doitsujin/dxvk>.
- Changes: none to the sources (only a `.gitignore` was removed).

```
                  Copyright (c) 2017 Philip Rebohle
                  Copyright (c) 2019 Joshua Ashton
                  Copyright (c) 2019 Robin Kertels
                  Copyright (c) 2023 Jeffrey Ellison

                          zlib/libpng license

This software is provided 'as-is', without any express or implied
warranty. In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

– The origin of this software must not be misrepresented; you must not
  claim that you wrote the original software. If you use this software
  in a product, an acknowledgment in the product documentation would be
  appreciated but is not required.

– Altered source versions must be plainly marked as such, and must not
  be misrepresented as being the original software.

– This notice may not be removed or altered from any source distribution.
```

## Khronos SPIR-V headers

- Where: `runtime/third_party/dxbc/include/spirv/thirdparty/spirv.hpp` and `GLSL.std.450.h`, shipped with the DXVK
  translator above.

```
Copyright (c) 2014-2024 The Khronos Group Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and/or associated documentation files (the "Materials"),
to deal in the Materials without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Materials, and to permit persons to whom the
Materials are furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Materials.

MODIFICATIONS TO THIS FILE MAY MEAN IT NO LONGER ACCURATELY REFLECTS KHRONOS
STANDARDS. THE UNMODIFIED, NORMATIVE VERSIONS OF KHRONOS SPECIFICATIONS AND
HEADER INFORMATION ARE LOCATED AT https://www.khronos.org/registry/

THE MATERIALS ARE PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM,OUT OF OR IN CONNECTION WITH THE MATERIALS OR THE USE OR OTHER DEALINGS
IN THE MATERIALS.
```

## AMD FidelityFX Super Resolution 1: MIT

- Where: `runtime/graphics/metal/shaders/mtlfx_rcas.comp` adapts RCAS (the sharpening pass of AMD's `ffx_fsr1.h`)
  to linear HDR input. It is compiled to SPIR-V and embedded in `libmachlator.so`, and sharpens the output of a game's
  MetalFX spatial upscaler (and of its temporal one when neither FSR 3.1 nor SGSR 2 can run). `fsr1_easu.frag` and `fsr1_rcas.frag` adapt EASU and RCAS as fragment passes for the
  "AMD FSR 1" choice of the overlay's upscaler (games without a MetalFX upscaler), which enlarges the frame to the
  screen when it is presented (`present_up` in `metal_runtime_present.inl`).
- Original: AMD FidelityFX FSR 1.0, <https://github.com/GPUOpen-Effects/FidelityFX-FSR>.

```
Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

## Mesa BPTC tables: MIT

- Where: `runtime/graphics/metal/shaders/bcn_decode_tables.glsl` holds the BC6H / BC7 partition, anchor and mode
  tables of Mesa's `src/util/format/texcompress_bptc_tmp.h`, repacked for GLSL. They are part of the GPU decoder
  `bcn_decode.comp` (written for this project), which unpacks BC textures on GPUs without BC support. Compiled to
  SPIR-V and embedded in `libmachlator.so`.
- Original: <https://gitlab.freedesktop.org/mesa/mesa>, `src/util/format/texcompress_bptc_tmp.h`.

```
Copyright (C) 2014 Intel Corporation

Permission is hereby granted, free of charge, to any person obtaining a
copy of this software and associated documentation files (the "Software"),
to deal in the Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, sublicense,
and/or sell copies of the Software, and to permit persons to whom the
Software is furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice (including the next
paragraph) shall be included in all copies or substantial portions of the
Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
DEALINGS IN THE SOFTWARE.
```

## Mesa (Zink, OpenGL over Vulkan): MIT, BSL-1.0

- Where: OpenGL games on Android draw through Mesa's Zink. <https://github.com/K1rAQu/Machlator-Zink> builds it, and
  libdrm through Mesa's own wrap, for Android arm64 from Mesa's release tarball (signature checked), with the few
  patches kept and explained there. `tools/zink_libs.py` names the release the APK takes and its SHA-256. The APK
  carries `libEGL_mesa.so` and `libgallium-<version>.so`, and the licence texts as `Mesa-*.txt`.
- Licences: what is compiled in is MIT (Mesa, libdrm) and BSL-1.0 (`src/c11/impl/threads_posix.c`). The GPL text in the
  Bison-generated parsers (`glcpp-parse.c`, `glsl_parser.cpp`, `program_parse.tab.c`) carries Bison's special
  exception, which allows them under any licence. Checked by the SPDX tags of every compiled source.
- Source: <https://gitlab.freedesktop.org/mesa/mesa>, <https://gitlab.freedesktop.org/mesa/drm>.

## Qualcomm Snapdragon Game Super Resolution 2: BSD-3-Clause

- Where: `runtime/graphics/metal/shaders/sgsr2_convert.comp` and `sgsr2_upscale.comp` are adapted from the two-pass
  compute variant of SGSR 2 (`sgsr/v2/include/glsl_2_pass_cs/`, commit d926f07). The changes are listed in the header
  of each file: the game's MetalFX inputs (reversed-Z depth, full-screen motion vectors), dynamic resolution, NaN
  cleaning, push constants instead of the uniform buffer, the five-sample path only. They are compiled to SPIR-V and
  embedded in `libmachlator.so`, and power the "SGSR 2" choice of the game's MetalFX upscaler.
- `runtime/graphics/metal/shaders/sgsr1.frag` adapts the one-pass SGSR 1 fragment shader (copyright 2023, same
  licence and repository) for the "Snapdragon SGSR 1" choice of the overlay's upscaler (games without a MetalFX
  upscaler), compiled to SPIR-V and embedded in `libmachlator.so`.
- Original: Snapdragon Game Super Resolution, <https://github.com/SnapdragonStudios/snapdragon-gsr>.

```
Copyright (c) 2023-2024, Qualcomm Innovation Center, Inc. All rights reserved.
SPDX-License-Identifier: BSD-3-Clause

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

3. Neither the name of the copyright holder nor the names of its
   contributors may be used to endorse or promote products derived from
   this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

## AMD FidelityFX Super Resolution 3.1 (upscaler, frame interpolation, optical flow): MIT

- Where: `runtime/third_party/fsr3/` holds GLSL shaders of the FidelityFX SDK 1.1.4 (FSR 3.1.4): `gpu/` (common
  headers, `fsr3upscaler/`, `frameinterpolation/`, `opticalflow/`, `spd/`, `fsr1/`) and `passes/` (the compute passes:
  eight of the upscaler, ten of frame interpolation and one of this project's own, seven of optical flow). `tools/build_fsr3_shaders.py` compiles
  them to SPIR-V (`runtime/graphics/metal/shaders/fsr3_*.spv.inc`, `fsr3fi_*.spv.inc`, `fsr3of_*.spv.inc`), which is
  embedded in `libmachlator.so`. Shaders only: AMD's host library is not used, the code that records the passes is
  written for this project (`metal_runtime_mtlfx.inl`, `metal_runtime_mtlfx_fsrfg.inl`).
- The upscaler powers the "FSR 3.1" choice of the game's MetalFX upscaler. Changed (marked "Machlator"):
  `gpu/fsr3upscaler/ffx_fsr3upscaler_callbacks_glsl.h`: the game's colour, depth and motion vectors are read from
  2D-array views with clamped coordinates, standard depth is flipped by a specialization constant, NaN/Inf in the
  inputs are cleaned, the output is a 2D-array storage image written only inside the output size, the two samplers
  moved to bindings 13 and 14, the luma history is declared rgba16f, the game's exposure and reactive mask are read from
  2D-array views, and masks the game does not give are not read; with `gpu/fsr3upscaler/ffx_fsr3upscaler_reproject.h`, an
  optional permutation reads the history through the device's cubic filter.
- Frame interpolation and optical flow power the "FSR 3.1" frame generation (the game's own frame generation and frame
  generation at present). Changed (marked "Machlator"):
  `gpu/frameinterpolation/ffx_frameinterpolation_callbacks_glsl.h`: the game's depth and motion vectors are read from
  2D-array views with clamped coordinates, standard depth is flipped by a specialization constant, non-finite motion is
  cleaned, the sampler moved to binding 20, the output image has a fixed format (rgba8 or rgba16f, two permutations)
  and can hold its colour in BGRA byte order (the constant buffer's spare word says so);
  `gpu/frameinterpolation/ffx_frameinterpolation.h`: a UI drawn into the frame, as marked by this project's own pass
  `passes/mlr_frameinterpolation_hud_mask_pass.glsl`, is left in place and kept out of the scene's colours, and bilinear
  reads through the linear sampler;
  `gpu/frameinterpolation/ffx_frameinterpolation_inpainting.h`: a translucent UI is put over the generated scene by the
  share of the scene seen through it;
  `gpu/opticalflow/ffx_opticalflow_callbacks_glsl.h` and `ffx_opticalflow_prepare_luma.h`: an input of half the frame's size;
  `gpu/opticalflow/ffx_opticalflow_compute_optical_flow_v5.h` and
  `passes/ffx_opticalflow_compute_optical_flow_advanced_pass_v5.glsl`: the two reductions over the work group use
  shared memory and atomics instead of subgroup (wave) operations, so the pass does not depend on the GPU's subgroup
  size.
- Original: AMD FidelityFX SDK, <https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK>.
- The licence text ships in the APK as `assets/licenses/AMD-FidelityFX-MIT.txt`.

```
Copyright (C) 2024 Advanced Micro Devices, Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files(the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions :

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

## FSR 4 Lite engine: GPL-3.0, with AMD's shaders and weights under MIT

- Where: `runtime/third_party/fsr4lite/`. It is built into its own library, `libmlr_fsr4lite.so`. The runtime
  (`libmachlator.so`) does not link against it. It loads the library with `dlopen` only when the user has chosen "FSR 4
  Lite" for the game's MetalFX upscaler, and talks to it only through the C functions in `fsr4lite_bridge.h`
  (`runtime/graphics/fsr4lite/fsr4lite_host.cpp`).
- Origin: <https://github.com/michaelisomer-cyber/Winlator-NeuralScale>, commit
  `6d102e3386093368311ae5a1592a44b04d535591`, GPL-3.0; the engine is WinNative's. `runtime/third_party/README.md` lists
  the changes made here.
- `runtime/third_party/fsr4lite/data/`: the compiled shaders and the weights of AMD's FSR 4.1.2 network (INT8, the light
  model), from AMD's FidelityFX SDK, as that repository carries them: MIT, the text below.
- Licence of the engine: GNU General Public License, version 3: `runtime/third_party/fsr4lite/LICENSE`, and in the APK
  `assets/licenses/GPL-3.0.txt`.
- Source: the complete source of `libmlr_fsr4lite.so`, and the build script that produces it (`tools/build_apk.py`,
  `build_fsr4lite`), are in this repository.
- Qualcomm's QNN libraries are not included. The launcher downloads them on the user's request (`NpuFiles.kt`); without
  them the network runs on the GPU.

```
Copyright © 2025 Advanced Micro Devices, Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files(the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions :

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

## NFRU frame generation: Apache-2.0

- Where: `runtime/third_party/nfru/` (shaders) and the description of the network's layers in
  `runtime/graphics/nfru/nfru_net.hpp`, compiled into `libmachlator.so`.
- Origin: written for Machlator after the Python of Arm's Neural Graphics Model Gym,
  <https://github.com/arm/neural-graphics-model-gym>. Copyright 2026 Arm Limited and/or its affiliates.
  `runtime/third_party/nfru/README.md` says which file follows which, and what was changed.
- Licence: Apache License, Version 2.0: `runtime/third_party/nfru/LICENSE.txt`, and in the APK
  `assets/licenses/Kotlin-Apache-2.0.txt` (the same text).
- The network (`nfru_v1_int8.pt`) is not included. The launcher downloads it from Arm's page on the user's request
  (`NfruFile.kt`), under the Arm AI Model Community License.

## Kotlin standard library: Apache-2.0

- Where: the launcher and the in-game overlay are written in Kotlin. The build dexes `kotlin-stdlib.jar`, from the
  Kotlin compiler it builds with, into the APK.
- Copyright JetBrains s.r.o. and Kotlin Programming Language contributors. <https://github.com/JetBrains/kotlin>
- Licence: Apache License, Version 2.0, <https://www.apache.org/licenses/LICENSE-2.0>. The build copies the licence
  and the NOTICE file of the compiler distribution it uses into the APK (`Kotlin-Apache-2.0.txt`,
  `Kotlin-NOTICE.txt`).

## Libraries of the launcher's Steam client: MIT, BSD, Apache-2.0

- Where: the launcher's Steam sign-in and downloads (`SteamSession.kt`, `SteamDownload.kt`) use JavaSteam. The
  libraries are not in the repository: `tools/steam_libs.py` downloads pinned versions from Maven Central, checks each
  file against a recorded SHA-256, and the build dexes them into the APK unmodified.
- JavaSteam 1.8.0 and its depot downloader (in.dragonbra): MIT, <https://github.com/Longi94/JavaSteam>
- Bouncy Castle 1.83 (org.bouncycastle): MIT, <https://www.bouncycastle.org/licence.html>
- Protocol Buffers 4.31.1 (com.google.protobuf): BSD-3-Clause, <https://github.com/protocolbuffers/protobuf>
- SLF4J API 2.0.17 (org.slf4j): MIT, <https://www.slf4j.org/license.html>
- XZ for Java 1.10 (org.tukaani): BSD Zero Clause, <https://tukaani.org/xz/java.html>. It also unpacks disk images
  packed with LZMA (`DmgImage.kt`).
- zstd-jni 1.5.7-6 with Zstandard (com.github.luben): BSD-2-Clause, <https://github.com/luben/zstd-jni>. Its native
  library is in the APK as `libzstd-jni-1.5.7-6.so`.
- Ktor 3.3.3 (io.ktor): Apache-2.0, <https://github.com/ktorio/ktor>
- OkHttp 5.3.2 and Okio 3.16.4 (com.squareup): Apache-2.0, <https://github.com/square>
- kotlinx.coroutines 1.10.2, kotlinx.serialization 1.9.0, kotlinx-io 0.8.0 (org.jetbrains.kotlinx): Apache-2.0
- Apache Commons Lang 3.20.0 (org.apache.commons): Apache-2.0, <https://commons.apache.org/proper/commons-lang/>
- In the APK: `assets/licenses/Steam-LIBRARIES.txt` (this list) and the licence and notice files found inside the
  libraries (`Steam-*.txt`). The text of the Apache License 2.0 is `Kotlin-Apache-2.0.txt`.

## FFmpeg: LGPL-2.1-or-later

- Where: the Linux package's `lib/` (`libavformat.so.62`, `libavcodec.so.62`, `libavutil.so.60`,
  `libswresample.so.6`, `libswscale.so.9`), opened at run time by `linux/host/android_media.cpp` to play games'
  movies. They are separate shared libraries: replace them with another FFmpeg 8 build of the same sonames, or delete
  `lib/` to use the system's.
- Source: <https://ffmpeg.org/releases/ffmpeg-8.0.1.tar.xz> (SHA-256
  `05ee0b03119b45c0bdb4df654b96802e909e0a752f72e4fe3794f487229e5a41`), unmodified, configured as in
  `linux/docker/Dockerfile` (no GPL or non-free parts).
- Licence: GNU Lesser General Public License v2.1 or later, carried as `lib/COPYING.LGPLv2.1`.

---

## LLVM libc++ and libc++abi: Apache-2.0 WITH LLVM-exception

- Where: every native library is linked with `-static-libstdc++` against the Android NDK's libc++.
- Licence: Apache License v2.0 with LLVM Exceptions, <https://llvm.org/LICENSE.txt>. The LLVM exception allows
  portions of the runtime that are embedded in object code to be redistributed without the attribution requirements
  of the Apache licence. They are listed here for completeness.

---

## AArchX: LGPL-2.1-or-later

AArchX (<https://github.com/mont127/AArchX>) is a from-scratch x86-64 to arm64 translator for macOS, an open-source
alternative to Rosetta 2. Machlator carries its translation core (decoder, lifter, arm64 code generator, JIT, signal
handling) as `runtime/third_party/aarchx/`, ported to Android: the macOS-only parts of the original (dyld shared
cache, the BSD/Mach syscall layer, the Objective-C bridge, the native-mode bridge) are left out, and `src/mlr_vm.c`,
`src/mlr_mem.c`, `src/mlr_host.c` make it a part of Machlator's own process. It is built as its own library,
`libocerz.so` (`build_aarchx` in `tools/build_apk.py`), not linked into `libmachlator.so`; it is opened with `dlopen` only when a
Mac game whose program is x86_64 only is started, or for the launcher's speed test.

Changes from the upstream sources: `include/ocerz/android_compat.h` (macOS API shims) and `include/ocerz/mlr.h` with
`src/mlr_*.c` added; conditional compilation for the macOS headers; the memory order, NaN results and flags of some
instructions in `jit.c` and `cpu.c`; calls between translated code and the process in `abi.c` and `abicall.s`; and
`tools/macho2elf.py` (Mach-O assembler syntax to ELF, for `leaf.s` and `abicall.s`). The history of
`runtime/third_party/aarchx/` in Machlator's repository shows every change.

AArchX is licensed under the GNU Lesser General Public License, version 2.1 or (at your option) any later version; the
text is shipped in the APK as `AArchX-LGPL-2.1.txt` (source: `runtime/third_party/aarchx/LICENSE`).

---

## GNU's C++ library (libstdc++): GPL-3.0 with the GCC Runtime Library Exception

Games built for Intel Macs up to about 2017 use `/usr/lib/libstdc++.6.dylib`, GNU's C++ library, which was a part of macOS.
`android-app/src/main/assets/x86/libstdc++.6.dylib` is that library made anew: the x86-64 code of the static library of
GCC 15.2.0 (<https://gcc.gnu.org>, the package 15.2.0-16ubuntu1 of Ubuntu), linked with two files of ours that give it the
sizes and functions of macOS (`runtime/x86/gnu_cxx/`), and written out as a Mach-O file by `tools/build_gnu_cxx.py`. It is
used only by such games, whose translated code calls it; nothing of it is linked into Machlator's own libraries. No file of
Apple's is in it.

- Copyright (C) Free Software Foundation, Inc.
- Licence: GNU General Public License, version 3 or (at your option) any later version, with the additional permissions of
  the GCC Runtime Library Exception, version 3.1. The texts are in the APK as `assets/licenses/GPL-3.0.txt` and
  `assets/licenses/GCC-RUNTIME-EXCEPTION-3.1.txt` (source: `runtime/x86/gnu_cxx/COPYING.RUNTIME`).
- Source: GCC 15.2.0, <https://ftp.gnu.org/gnu/gcc/gcc-15.2.0/>, directory `libstdc++-v3`; Ubuntu's package `gcc-15`,
  <https://launchpad.net/ubuntu/+source/gcc-15>; and the files named above in this repository.

---

## CyPort: MIT

CyPort (<https://github.com/Thijs2004/CyPort>) runs the macOS build of Cyberpunk 2077 on iOS. CyPort-Android is a
separate project for Android. It reuses none of CyPort's iOS code (Swift launcher, UIKit, direct Metal). It does use
CyPort as a technical specification: its approach to retargeting load commands, the list of AppKit / IOKit /
CoreAudio classes and stubs the game needs, and its ideas for memory patches, worker threads and input. In particular:

- `tools/android_retarget.py` follows the method of CyPort's `tools/ios_retarget.py`: parse the load commands, and
  check the expected bytes before every patch;
- the GOG Galaxy SignIn timeout shim in `runtime/loader/symbol_resolver.cpp` follows CyPort's idea of not waiting for a
  desktop client that is not there.

CyPort's licence notice is reproduced below for those adapted parts:

```
MIT License

Copyright (c) 2026 Thijs Mussig

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

## bg3mfx: MIT

bg3mfx (<https://github.com/AndrewTriesToCode/bg3mfx>, version 0.10.0) is a mod for the Mac version of Baldur's Gate 3.
`runtime/profiles/bg3/` and `runtime/graphics/metal/metal_runtime_bg3fx.inl` use its addresses, checked instruction words
and patches for the game, its animation kernels (`granny_kernels.h`), its sun shadow mask shader (`bg3_shadow_mask.inc`)
and its description of how the game's image goes from TAA to FSR 1:

```
MIT License

Copyright (c) 2026 AndrewTriesToCode

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## SQLite: public domain

`runtime/third_party/sqlite3/` (SQLite 3.50.4, `libmlr_sqlite3.so`). The authors of SQLite have dedicated the code to the
public domain (https://sqlite.org/copyright.html); no notice is required.
