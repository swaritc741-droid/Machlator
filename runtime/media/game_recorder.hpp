#pragma once

// The screen recorder's file: the phone's video encoder, the game's own sound encoded beside it, both written to an MP4.
// The frames come from the Metal runtime (metal_runtime_recorder.inl), which also decides when a recording starts and ends;
// the sound is handed over by every output of the runtime (audio_shim.cpp, av_media.cpp) with tap_sound. Android only:
// elsewhere open() fails and nothing is tapped.
//
// The player chooses the encoder: Android's own H.264 encoder, which works on the processor (the default since 0.6.48), or the
// phone's. A game that keeps the GPU busy holds the phone's up: of Path of Exile 2 it finished 19 pictures a second of 37 (log
// 212135 of 2026-12-22), Android's kept up. From 0.5.73 to 0.6.47 both worked for the first two seconds and the better one went
// on. The phone's makes the recording where Android's does not start.
//
// The encoder takes the frames as NV12 from memory (give_frame). Through its surface the phone's gets RGBA, which it turns
// into YUV itself; Qualcomm's does that one picture at a time and, it seems, on the GPU, behind the game's frames: 9 frames a
// second of 34 (logs 185125 and 205523). The surface is left for encoders that take nothing else.

#include <atomic>
#include <cstdint>
#include <string>

struct ANativeWindow;

namespace machlator::media::recorder {

struct Format {
    std::string path;           // the MP4 to write
    uint32_t width = 0, height = 0;
    int turn = 0;               // degrees clockwise a player turns the picture by
    uint32_t fps = 60;          // expected; every frame carries its own time anyway
    uint32_t quality = 1;       // 0 small file, 1 good, 2 best
    bool processor = false;     // Android's own encoder on the processor: H.264, at most processor_share of the picture
    bool hevc = false;          // the phone's encoder only
    bool microphone = false;    // the player's voice over the game's sound (the app holds RECORD_AUDIO)
    bool surface = false;       // only through the encoder's surface (Debug switch)
};

// The player's choice for the next recording. Not one of the RecordOptions: metal_api.hpp counts for the shader translator's id.
inline std::atomic<bool> g_on_processor{true};

// Starts the encoders. False with the reason in *error. One recording at a time. *surface: null when the frames go through
// give_frame; else the surface they are drawn into (owned by the recorder, valid until close()).
bool open(const Format& format, ANativeWindow** surface, std::string* error);

// The frame shown at `shown_ns` (CLOCK_MONOTONIC): NV12 in BT.709, limited range, `row` bytes a line, the colour right after
// the lines of luma. Waits a few milliseconds at most. Busy: the encoder has no room yet, the same frame is to come again.
// The first frame is the beginning of the file.
enum class Given { Taken, Busy, Failed };
Given give_frame(const uint8_t* nv12, uint32_t row, int64_t shown_ns);

// The frame shown at `shown_ns` was queued into the surface between `from_ns` and `to_ns`.
void frame_sent(int64_t from_ns, int64_t to_ns, int64_t shown_ns);

// "" while all is well; else why the recording cannot go on (an encoder or the storage failed).
std::string failure();
uint64_t bytes_written();
bool microphone_running();

// Ends the file: the encoders' last frames, the index. Blocks for as long as that takes (at most a few seconds). False with
// *error: there is no usable file (it has been removed).
bool close(std::string* error);

// --- sound, from any thread; costs one atomic load while nothing is recorded ---
extern std::atomic<bool> g_tapping;
// `frames` interleaved frames of `channels` the output `key` plays from now on. Never waits and never allocates.
void tap_sound_now(const void* key, const float* pcm, uint32_t frames, uint32_t channels, uint32_t rate);
inline void tap_sound(const void* key, const float* pcm, uint32_t frames, uint32_t channels, uint32_t rate) {
    if (g_tapping.load(std::memory_order_acquire)) tap_sound_now(key, pcm, frames, channels, rate);
}
void tap_sound_now(const void* key, const int16_t* pcm, uint32_t frames, uint32_t channels, uint32_t rate);
inline void tap_sound(const void* key, const int16_t* pcm, uint32_t frames, uint32_t channels, uint32_t rate) {
    if (g_tapping.load(std::memory_order_acquire)) tap_sound_now(key, pcm, frames, channels, rate);
}

}  // namespace machlator::media::recorder
