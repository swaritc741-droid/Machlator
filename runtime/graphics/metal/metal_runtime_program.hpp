// What a program's start hook (game::StartProgram) says about the way it uses Metal, and settings, as far as no part of metal_api.hpp:
// that file counts towards the shader translator's version, and a change to it empties every game's shader cache.
#pragma once

#include "metal_runtime_device_readings.hpp"  // what the launcher reads of the phone for the log

namespace machlator::gfx::metal {

// The program makes a render pipeline only when a draw of the frame it is working on needs it, on whichever thread, and that
// frame waits for the call: once there are frames, newRenderPipelineState returns at once (PsoCreateWait). Before the program
// starts.
void set_pipelines_made_for_draws(bool on);
// This program makes its shaders long before it draws with them, and its pipelines only at the draw: the driver compiles
// each shader in the background as soon as it is made (metal_runtime_shaders_ahead.inl).
void compile_shaders_ahead(bool on);
// This program's shaders count on not-a-number and the infinities (kTranslatorAbHonestNan, as MACHLATOR_HONEST_NAN=1 does for any
// game). After the options are set, before the Vulkan device and the first shader.
void keep_honest_nan();
// This program asks for its drawables and shows them on a thread of its own, after the frame was recorded, and starts its
// frames when it hears that an earlier one was shown: a frame rate limit is held where the pictures go out and not in
// nextDrawable, and the presented handlers run after the present (limit_at_present). Before the program starts.
void present_from_own_thread(bool on);
// After offer_metal4: MetalFX's spatial scaler works with the program's Metal 4 command buffers, and the device makes the
// MTL4Compiler such a scaler is asked for with. That compiler is good for nothing else, so the program must not build its
// pipelines through one (metal_runtime_mtl4.inl). The frame interpolator goes on saying no.
void offer_metal4_scaler();
// The same for the temporal scaler, which then is the upscaler the player chose (FSR 3.1, SGSR 2 ...). The compiler is there
// only from the program's first question about the scaler's range on, so a program that looks for one at its start for its
// pipelines finds none.
void offer_metal4_temporal_scaler();
// FSR 3.1's upscaler reads the frame at nine places per output pixel, as AMD's does, instead of five (the default: about a fifth
// less work in its heaviest pass; with nine still details flicker less). The player's setting beside set_fsr3_options, any time.
void set_fsr3_nine_samples(bool on);
// GPU time of work that never was a command buffer of this runtime: the frames OpenGL draws (graphics/gl), through a device of
// their own. For the GPU load and what is decided by it. `waited_for`: the copy that shows the frame waited for it on the
// GPU, so the span of that command buffer has it in already.
void note_opengl_gpu_time(uint64_t ns, bool waited_for);
// Launcher Debug, Runtime switches (off by default): supportsFamily: answers yes for Apple8 (1008), not Apple9, on a GPU
// with 64-bit atomics in buffers and images. Before the game starts.
void set_apple8_family(bool on);

}  // namespace machlator::gfx::metal
