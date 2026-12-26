#pragma once

// Mesh draws as compute work (metal_runtime_mesh_fallback.inl): what is decided there without a device
// (tests/test_metal_logic/mesh_fallback_test.cpp).

#include <algorithm>
#include <cstdint>
#include <unordered_map>

namespace machlator::gfx::metal {

// Which render passes will have mesh draws. Vulkan has no compute work inside a pass, so it goes in front of it, and a place
// there has to be kept when the pass begins, before the game has drawn anything. Games draw the same passes in every frame:
// what a pass did the last times is what it will do. One nobody expected is ended at its first such draw and gone on with
// behind the compute work, which costs a load and a store of everything it draws into.
//
// A pass is known by its attachments, and until it has been seen, by what it looks like (formats, size): a game with several
// sets of targets, or one that makes them anew, has the same kind of pass each time.
class MeshPassHistory {
public:
    // How many times in a row it may come without them. More for the pass itself: a place kept for nothing costs little.
    static constexpr uint32_t kQuiet = 32, kQuietKind = 8;
    static constexpr size_t kMost = 4096;  // passes kept, attachments long gone among them

    bool expected(uint64_t attachments, uint64_t kind) const {
        if (const auto it = passes_.find(attachments); it != passes_.end()) return it->second < kQuiet;
        const auto it = kinds_.find(kind);
        return it != kinds_.end() && it->second < kQuietKind;
    }
    void ended(uint64_t attachments, uint64_t kind, bool drew) {
        note(passes_, attachments, drew);
        note(kinds_, kind, drew);
    }

private:
    using Seen = std::unordered_map<uint64_t, uint32_t>;  // how many times since it had such a draw; kNever
    static constexpr uint32_t kNever = UINT32_MAX;
    static void note(Seen& seen, uint64_t key, bool drew) {
        if (seen.size() >= kMost && !seen.contains(key)) seen.clear();
        uint32_t& n = seen.emplace(key, kNever).first->second;
        n = drew ? 0 : n == kNever ? kNever : n + 1;
    }
    Seen passes_, kinds_;
};

// How large the next arena is, the buffer that takes the vertices of a command buffer's mesh draws. The shaders count what they
// asked for in vain (`missed`: there was such), so `asked` says what would have been enough, but for the threadgroups that were
// never started and the indices of what is not there. A quarter is kept for indices (MeshArenaHead::holds): half as much again as
// what was asked for leaves that and some room.
class MeshArenaSize {
public:
    static constexpr uint64_t kLeast = 8ull << 20, kStep = 4ull << 20;
    // Without fullDrawIndexUint32 a draw may name vertices up to 2^24 - 2, and one has 16 bytes at least.
    static constexpr uint64_t kMost = 252ull << 20;
    // Command buffers after which it may shrink to what they needed. Some 35 s of play: with 256 it shrank while the player looked
    // at less ground, and a part of the ground was missing for a picture as soon as they turned round.
    static constexpr uint32_t kWindow = 1024;

    uint64_t next() const { return next_; }
    void came_back(uint64_t bytes, uint64_t asked, bool missed) {
        uint64_t want = asked + asked / 2;
        if (missed) want = std::max(want, bytes * 2);
        want = std::clamp((want + kStep - 1) / kStep * kStep, kLeast, kMost);
        peak_ = std::max(peak_, want);
        next_ = std::max(next_, want);
        if (++seen_ < kWindow) return;
        next_ = peak_;
        peak_ = kLeast;
        seen_ = 0;
    }
    // Is one of this size good for the next command buffer, or is memory better given back?
    bool fits(uint64_t bytes) const { return bytes >= next_ && bytes <= next_ * 2; }

private:
    uint64_t next_ = kLeast, peak_ = kLeast;
    uint32_t seen_ = 0;
};

// The arenas are of a few sizes, told apart by the tables of the draw one is taken for. Assassin's Creed Shadows on a phone: its
// ground's main draw has 1024 threadgroups, 16 MiB of tables, and wants up to 48 MiB; the other command buffer a frame with such
// draws, into depth only, wants some 10. With one size for all, some 750 MiB of arenas were there at a time.
class MeshArenaSizes {
public:
    static constexpr int kKinds = 3;
    static constexpr int kind_of(uint64_t tables) { return tables < (1ull << 20) ? 0 : tables < (8ull << 20) ? 1 : 2; }

    MeshArenaSize& operator[](int kind) { return size_[kind]; }
    const MeshArenaSize& operator[](int kind) const { return size_[kind]; }
    bool fits(uint64_t bytes) const {
        for (const MeshArenaSize& s : size_) {
            if (s.fits(bytes)) return true;
        }
        return false;
    }
    // What a new one gets whose first draw needs `bytes`, its tables and the arena's head.
    uint64_t for_draw(uint64_t bytes) const {
        const uint64_t twice = (bytes * 2 + MeshArenaSize::kStep - 1) / MeshArenaSize::kStep * MeshArenaSize::kStep;
        return std::max(size_[kind_of(bytes)].next(), std::min(twice, MeshArenaSize::kMost));
    }

private:
    MeshArenaSize size_[kKinds];
};

}  // namespace machlator::gfx::metal
