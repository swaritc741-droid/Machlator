#pragma once

// Mesh draws as compute work (metal_runtime_mesh_fallback.inl): what is decided there without a device
// (tests/test_metal_logic/mesh_fallback_test.cpp).

#include <algorithm>
#include <cstdint>
#include <iterator>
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

// How large the arena is, the buffer that takes the tables, the vertices and the indices of a pass's mesh draws. There is one, and
// all command buffers fill it in turn (metal_runtime_mesh_fallback.inl). Up to 0.6.44 each had its own, of a size of its own:
// where the ground of Assassin's Creed Shadows needed a little more from second to second, every step made new ones for all command
// buffers on the way, and the ones before them stayed for half a minute: 2.1 GiB after 50 s.
//
// The shaders count what they asked for in vain (`missed`: there was such), so `asked` says what would have been enough, but for
// the threadgroups that were never started and the indices of what is not there. A quarter is kept for indices
// (MeshArenaHead::holds): half as much again as what was asked for leaves that and some room. Few sizes, far apart: a need that
// creeps up makes a new one two or three times in all.
class MeshArenaPlan {
public:
    static constexpr uint64_t kMiB = 1ull << 20;
    // Without fullDrawIndexUint32 a draw may name vertices up to 2^24 - 2, and one has 16 bytes at least: no more than 252 MiB.
    static constexpr uint64_t kSizes[] = {8 * kMiB, 16 * kMiB, 32 * kMiB, 64 * kMiB, 96 * kMiB, 128 * kMiB, 192 * kMiB, 252 * kMiB};
    static constexpr uint64_t kLeast = kSizes[0], kMost = kSizes[std::size(kSizes) - 1];
    // Nothing is known yet of draws with large tables: what they write is several times as much.
    static constexpr uint64_t kFirst = 96 * kMiB;
    // Pictures with such draws after which it may shrink to what they needed, and for which a size there was no memory for is not
    // asked for again.
    static constexpr uint32_t kWindow = 1024;

    static constexpr uint64_t size_for(uint64_t bytes) {
        for (const uint64_t s : kSizes) {
            if (s >= bytes) return s;
        }
        return kMost;
    }
    static constexpr uint64_t room_for(uint64_t asked) { return size_for(asked + asked / 2); }

    // Is one of `has` bytes right for a pass whose tables take `tables` so far?
    bool good(uint64_t has, uint64_t tables) const { return has == next_ && has >= std::min(room_for(tables), most_); }
    // The size of the one to make for it. 0: there is no memory for any.
    uint64_t make(uint64_t tables, uint64_t present) {
        if (most_ != kMost && present >= again_) {
            most_ = kMost;
            next_ = std::max(next_, kLeast);
        }
        if (room_for(tables) > next_) next_ = std::max(room_for(tables), size_for(std::min(tables * 6, kFirst)));
        return next_ = std::min(next_, most_);
    }
    // There was no memory for it.
    void refused(uint64_t size, uint64_t present) {
        most_ = 0;
        for (const uint64_t s : kSizes) {
            if (s < size) most_ = s;
        }
        next_ = std::min(next_, most_);
        again_ = present + kWindow;
    }
    // The GPU is done with a pass: it asked for so much of one of `bytes`.
    void came_back(uint64_t bytes, uint64_t asked, bool missed, uint64_t present) {
        uint64_t want = room_for(asked);
        if (missed) want = std::max(want, size_for(bytes + 1));  // what was not started did not ask
        want = std::min(want, most_);
        peak_ = std::max(peak_, want);
        next_ = std::max(next_, want);
        if (present == last_) return;
        last_ = present;
        if (++seen_ < kWindow) return;
        if (peak_ * 2 <= next_) next_ = peak_;  // a new one costs a moment: not for less
        peak_ = 0;
        seen_ = 0;
    }
    uint64_t next() const { return next_; }

private:
    uint64_t next_ = kLeast, peak_ = 0;
    uint64_t most_ = kMost, again_ = 0;  // what there is memory for, until that present
    uint64_t last_ = 0;
    uint32_t seen_ = 0;
};

}  // namespace machlator::gfx::metal
