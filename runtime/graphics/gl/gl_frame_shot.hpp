#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// One frame of an OpenGL game, call by call, for finding out what draws a picture wrong: the panel's Debug button "Frame
// probe" (metal_runtime_frame_probe.inl does it for games on Metal). For every draw, clear and copy of the next frame the
// state it ran with, its shader's textures and values, and what it changed in the picture. Kept as a folder beside the
// log: frame.txt, a PNG after each call that changed something, the shaders' texts, the textures in use.
namespace machlator::gfx::gl {

// True once a frame went to the screen through OpenGL: the button's request is for this file then.
bool shows_frames();

// The next whole frame is recorded into <log_dir>/gl_frame_<label>. False while one is being recorded. Any thread.
bool request_frame_shot(const std::string& label, const std::string& log_dir);

// From now on the file <log_dir>/machlator_probe asks for one too (its first line is the label; it is taken away), as it does
// in a game on Metal with performance diagnostics on. Before the game starts.
void watch_for_frame_shot(const std::string& log_dir);

// The frame on the current context is complete and about to be shown; framebuffer 0 is `width` x `height`.
void frame_shot_boundary(uint32_t width, uint32_t height);

// For a function whose calls are recorded: a function that calls `host` and notes the call while a frame is recorded.
// `host` itself for every other one.
void* frame_shot_entry(std::string_view name, void* host);

}  // namespace machlator::gfx::gl
