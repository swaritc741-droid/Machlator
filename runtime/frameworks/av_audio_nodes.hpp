#pragma once

#include <cstdint>

#include "../audio/audio_abi.hpp"
#include "../audio/audio_shim.hpp"
#include "../objc/objc_runtime.hpp"

// AVFAudio's nodes that play buffers or work on sound (av_audio_nodes.cpp), and what they share with the engine, the
// formats and the channel layouts, which are registered in frameworks_core.cpp.

namespace machlator::frameworks {

// What an AVAudioFormat object says. False: not one of ours.
struct SoundFormat {
    double sample_rate = 48000.0;
    uint64_t common_format = 1;  // AVAudioCommonFormat: 1 float, 2 double, 3 int16, 4 int32
    bool interleaved = false;
    audio::StreamDesc desc{};
    audio::ChannelLayoutDesc layout;
};
bool sound_format(const void* format, SoundFormat* out);
void* stereo_sound_format();  // 48 kHz, two planes of floats; lives for the whole run

// AVAudioNode, AVAudioPlayerNode, AVAudioMixerNode, AVAudioUnit(Effect), AVAudioPCMBuffer, AVAudioConverter, AUAudioUnit and
// its busses. After NSObject, before the game's images.
void register_av_audio_nodes(objc::ObjcClass* nsobject);

// The engine's side: called by AVAudioEngine's methods for every node, whatever it is.
void sound_node_attach(void* engine, void* node);
void sound_node_detach(void* engine, void* node);
void sound_node_connect(void* engine, void* src, void* dst, void* format);
void sound_node_disconnect_output(void* node);
void sound_node_disconnect_input(void* node);
void sound_engine_prepare(void* engine);  // before it starts: the audio units get ready to work
void sound_engine_forget(void* engine);

}  // namespace machlator::frameworks
