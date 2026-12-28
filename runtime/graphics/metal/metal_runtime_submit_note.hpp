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

// What a command buffer shows a frame with. It has none of the game's shaders, so its trace says "(no shaders)", and it can
// stand for two reasons: its own passes, or the screen that has not given the image back it waits for. Resident Evil Village
// on an Xclipse 540 stood for 10.5 s in one, soon after FSR 1 was turned on, and the log could not say which (2026-12-26).
// Where the driver has markers the GPU writes how far it came: two words for each such command buffer.
struct ShowNote {
    enum By : uint8_t { kNone, kCopy, kFsr1, kSgsr1 };
    By by = kNone;
    uint8_t passes = 0;  // of the frame shown, and of generated ones shown by the same command buffer
    uint16_t sw = 0, sh = 0, dw = 0, dh = 0;
    uint32_t mark = 0;  // its number in the two words, 0 = the driver has no markers
};

// A mark's number is told by its low 24 bits (finished_word), which are never 0: memory nobody wrote to is.
inline uint32_t next_mark(uint32_t last) {
    do {
        ++last;
    } while ((last & 0xffffff) == 0);
    return last;
}
inline uint32_t finished_word(uint32_t mark, uint32_t passes) { return mark << 8 | (passes & 0xff); }

// `begun` and `finished`: the two words as they are now. `alone`: the command buffer holds nothing in front of the passes.
inline std::string show_text(const ShowNote& n, uint32_t begun, uint32_t finished, bool alone) {
    if (n.by == ShowNote::kNone) return "shows a frame";
    std::string s = n.by == ShowNote::kFsr1 ? "shows a frame with AMD FSR 1, "
                    : n.by == ShowNote::kSgsr1 ? "shows a frame with Qualcomm SGSR 1, "
                                               : "shows a frame with a plain copy, ";
    s += std::to_string(n.sw) + "x" + std::to_string(n.sh) + " -> " + std::to_string(n.dw) + "x" + std::to_string(n.dh);
    if (n.mark == 0) return s;
    const uint32_t done = (finished >> 8) == (n.mark & 0xffffff) ? finished & 0xff : 0;
    if (done >= n.passes) return s + ": the GPU has finished its passes";
    if (begun == n.mark || done != 0) {
        return s + ": the GPU is in pass " + std::to_string(done + 1) + " of " + std::to_string(n.passes);
    }
    return s + (alone ? ": the GPU has not begun it: it waits for the screen to give the image back, or another program has the GPU"
                      : ": the GPU has not come to it yet, it is in the work in front");
}

}  // namespace machlator::gfx::metal::submit_note
