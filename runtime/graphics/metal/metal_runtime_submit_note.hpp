#pragma once

// What a submission holds besides shaders, in numbers, for the report of a lost GPU. A command buffer's trace names its
// shaders only: Assassin's Creed Shadows lost the device three times at a command buffer of "(no shaders)", twice with the
// textures uploaded in front of it refused first, and the log had nothing about either (2026-12-23). No device, no locks.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

namespace machlator::gfx::metal::submit_note {

// Pieces of work of one kind: how many, their bytes (buffers) or the largest of them (pictures).
struct WorkCount {
    uint32_t n = 0;
    uint32_t w = 0, h = 0;
    uint64_t bytes = 0;
    void buffer(uint64_t size) {
        ++n;
        bytes += size;
    }
    void picture(uint32_t width, uint32_t height) {
        ++n;
        if (static_cast<uint64_t>(width) * height > static_cast<uint64_t>(w) * h) w = width, h = height;
    }
};

// One command buffer.
struct WorkNote {
    WorkCount buffer_copies, fills, uploads, readbacks, texture_copies, mipmaps;
    uint32_t passes = 0;  // render passes, also those that only clear
};

// One batch of work for new resources, submitted in front of command buffer `seq` (flush_init_locked).
struct InitBatchNote {
    uint64_t seq = 0;
    WorkCount zeroed;       // ranges of memory filled with zero
    uint32_t new_images = 0;
    uint32_t cleared = 0;   // of them cleared to zero
    WorkCount uploads;      // copies into pictures (replaceRegion)
    uint32_t converted = 0;  // pictures unpacked by a compute shader first (BCn)
    uint64_t staging_bytes = 0;
    int result = 0;         // VkResult of its submission
};

inline void note_add(std::string& out, const std::string& item) {
    if (!out.empty()) out += ", ";
    out += item;
}
inline std::string size_text(uint64_t bytes) {
    char b[32];
    if (bytes >= 1024 * 1024) std::snprintf(b, sizeof(b), "%.1f MiB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    else std::snprintf(b, sizeof(b), "%.1f KiB", static_cast<double>(bytes) / 1024.0);
    return b;
}
inline void note_buffers(std::string& out, const char* what, const WorkCount& c) {
    if (c.n) note_add(out, std::to_string(c.n) + " " + what + " (" + size_text(c.bytes) + ")");
}
inline void note_pictures(std::string& out, const char* what, const WorkCount& c) {
    if (c.n) note_add(out, std::to_string(c.n) + " " + what + " (largest " + std::to_string(c.w) + "x" + std::to_string(c.h) + ")");
}

// Empty when there was none of it.
inline std::string work_text(const WorkNote& w) {
    std::string s;
    if (w.passes) note_add(s, std::to_string(w.passes) + " render passes");
    note_buffers(s, "buffer copies", w.buffer_copies);
    note_buffers(s, "buffer fills", w.fills);
    note_pictures(s, "texture uploads", w.uploads);
    note_pictures(s, "texture readbacks", w.readbacks);
    note_pictures(s, "texture copies", w.texture_copies);
    note_pictures(s, "mipmap chains", w.mipmaps);
    return s;
}
inline std::string batch_text(const InitBatchNote& b) {
    std::string s;
    if (b.new_images) note_add(s, std::to_string(b.new_images) + " new textures" +
                                      (b.cleared ? " (" + std::to_string(b.cleared) + " cleared)" : std::string()));
    note_pictures(s, "texture uploads", b.uploads);
    if (b.converted) note_add(s, std::to_string(b.converted) + " unpacked by a shader");
    if (b.staging_bytes) note_add(s, size_text(b.staging_bytes) + " of upload buffers");
    note_buffers(s, "memory ranges zeroed", b.zeroed);
    return s.empty() ? "nothing" : s;
}

}  // namespace machlator::gfx::metal::submit_note
