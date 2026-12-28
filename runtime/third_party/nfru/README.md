# runtime/third_party/nfru: the passes around the NFRU network

Frame generation with a small neural network on the phone's NPU ("NFRU" in the launcher and the in-game panel, engine 2 of
`set_present_fg_engine`). The network weighs four colours for every pixel; everything before and after it is here, as compute
shaders (GLSL). `python tools/build_fsr3_shaders.py nfru` compiles them into `runtime/graphics/metal/shaders/nfru_*.spv.inc`,
which go into `libmachlator.so`. The host code is `runtime/graphics/metal/metal_runtime_mtlfx_nfru.inl` and
`runtime/graphics/nfru/`.

## Where it comes from

Written for Machlator (2026-12-26) after the Python of Arm's Neural Graphics Model Gym,
<https://github.com/arm/neural-graphics-model-gym>, Copyright 2026 Arm Limited and/or its affiliates, Apache-2.0
(`LICENSE.txt`; that repository has no NOTICE file). Two of the files here follow none of Arm's:

| File | After |
|---|---|
| `nfru_warp_motion.glsl`, `nfru_warp_flow.glsl`, `nfru_fill.glsl` | `motion.py` |
| `nfru_prepare.glsl` | `preprocess.py` |
| `nfru_blend.glsl` | `postprocess.py` |
| `nfru_camera.glsl` | nothing of Arm's: the camera's movement, found from the game's vectors |
| `nfru_common.h` | shared declarations, ours |

What differs from Arm's code: the camera's matrices are not given but found; the optical flow is that of FSR 3.1's search; what
lies under the game's interface does not count, neither in the network's input nor in the generated picture, and the interface
itself stays where it is; the network's answer is read as its 8-bit values.

Arm's own shaders (the `.comp` and `.frag` files beside the network on Hugging Face) are under another licence and are not used.

## The network is not here

Arm publishes the network under its AI Model Community License. It is in neither the repository nor the APK: the player downloads
`nfru_v1_int8.pt` from Arm's page on Hugging Face in the launcher (Components, `NfruFile.kt`) once they have accepted that
licence. `runtime/graphics/nfru/nfru_net.hpp` reads that file on the phone; how its layers hang together is taken from the Python
above (`nfru_v1_nn.py`). It runs through Qualcomm's QNN, whose files the player downloads for FSR 4 Lite as well
(`libmlr_fsr4lite.so`, `fsr4lite/fsr4_qnn.c`).
