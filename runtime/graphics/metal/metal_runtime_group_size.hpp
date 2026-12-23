// The size of a kernel's thread group, told before its first dispatch.
//
// Metal gets the size with the dispatch, and the pipeline is compiled for it. A game makes its kernels as it loads an
// effect and dispatches them when the effect first plays: Path of Exile 2 (0.5.68, logs 175447 and 175931) stood still at 53
// to 100 dispatches of a run, 11 to 15 s in all, up to 4.1 s in one frame, for pipelines whose kernels it had made up to 75 s
// before. The size a kernel was dispatched with is known from the second run on (the PSO library's "U" lines); this is for
// the first one.
//
// A shader made by Apple's Metal shader converter from HLSL says how many threads a group has (air.max_work_group_size),
// though not how they lie. That follows from what the kernel does: one that writes a picture works in tiles, one that only
// writes buffers in a row. And the game itself tells it as it goes on: GroupSizes counts what it dispatched.
//
// No Vulkan here: tests/test_metal_logic/group_size_test.cpp runs it on a PC.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "air_module.hpp"

namespace machlator::gfx::metal {

struct GroupSize {
    uint32_t x = 0, y = 0, z = 0;
    bool operator==(const GroupSize& o) const { return x == o.x && y == o.y && z == o.z; }
    explicit operator bool() const { return x != 0; }
};

// What the kernel writes, as far as it says anything of its group.
enum class KernelWrites : uint32_t { kBuffers = 0, kPicture = 1, kVolume = 2 };

// Kernels whose groups are likely alike: how many threads, and what they write. 0 = its shader does not say.
using GroupClass = uint32_t;
constexpr GroupClass group_class(uint32_t threads, KernelWrites w) { return threads << 2 | static_cast<uint32_t>(w); }
// Kernels that do not say it, in a program known to give all of them one size (GroupSizes::set_unsaid).
constexpr GroupClass kSaysNothing = 3;

// !{!"air.max_work_group_size", i32 N} among the kernel's metadata, and its texture writes among the module's names.
inline GroupClass group_class_of(const air::AirModule& mod) {
    for (const air::AirMdNode& n : mod.md_nodes) {
        if (n.elems.size() < 2 || n.elems[0] == 0 || n.elems[1] == 0) continue;
        if (n.elems[0] > mod.md_nodes.size() || n.elems[1] > mod.md_nodes.size()) continue;
        if (mod.md_nodes[n.elems[0] - 1].str != "air.max_work_group_size") continue;
        const air::AirMdNode& v = mod.md_nodes[n.elems[1] - 1];
        if (!v.is_val || v.val_idx >= mod.values.size()) return 0;
        const uint64_t threads = mod.values[v.val_idx].u_val;
        if (threads == 0 || threads > 4096) return 0;
        const auto calls = [&mod](const char* name) { return mod.strtab.find(name) != std::string::npos; };
        return group_class(static_cast<uint32_t>(threads), calls("air.write_texture_3d") ? KernelWrites::kVolume
                                                           : calls("air.write_texture_2d") || calls("air.write_texture_cube")
                                                               ? KernelWrites::kPicture
                                                               : KernelWrites::kBuffers);
    }
    return 0;
}

// How such a group usually lies: in a row, a square (or two next to each other), a cube. No size: not known.
inline GroupSize usual_group(GroupClass c) {
    const uint32_t threads = c >> 2;
    const auto writes = static_cast<KernelWrites>(c & 3);
    if (threads == 0) return {};
    if (writes == KernelWrites::kBuffers) return {threads, 1, 1};
    if ((threads & (threads - 1)) != 0) return {};
    uint32_t bits = 0;
    while (1u << bits < threads) ++bits;
    if (writes == KernelWrites::kPicture) return {1u << (bits + 1) / 2, 1u << bits / 2, 1};
    if (bits % 3 != 0) return {};
    return {1u << bits / 3, 1u << bits / 3, 1u << bits / 3};
}

class GroupSizes {
public:
    // The size this program gives the kernels whose shaders say nothing. Super Mario Odyssey through nxnative (0.5.69, log
    // 195841) made its 13 kernels as it started, 32x1x1 all, and stood still for 0.4 - 2.9 s at the first dispatch of 11.
    void set_unsaid(GroupSize size) {
        std::lock_guard lock(mtx_);
        unsaid_ = size;
        has_unsaid_.store(static_cast<bool>(size), std::memory_order_relaxed);
    }
    bool has_unsaid() const { return has_unsaid_.load(std::memory_order_relaxed); }

    // The size most dispatches of such kernels had in this run, before any the usual one.
    GroupSize likely(GroupClass c) const {
        std::lock_guard lock(mtx_);
        const auto it = seen_.find(c);
        if (it == seen_.end()) return c == kSaysNothing ? unsaid_ : usual_group(c);
        const auto best = std::max_element(it->second.begin(), it->second.end(),
                                           [](const Seen& a, const Seen& b) { return a.times < b.times; });
        return best->size;
    }

    // A kernel of class `c` was dispatched for the first time. True: with the size likely() would have told.
    bool dispatched(GroupClass c, GroupSize size) {
        const bool told = likely(c) == size;
        std::lock_guard lock(mtx_);
        auto& all = seen_[c];
        if (all.empty()) {
            // One other kernel does not refute it.
            if (const GroupSize usual = c == kSaysNothing ? unsaid_ : usual_group(c)) all.push_back({usual, 1});
        }
        const auto it = std::find_if(all.begin(), all.end(), [&](const Seen& s) { return s.size == size; });
        if (it != all.end()) ++it->times;
        else all.push_back({size, 1});
        return told;
    }

    // Is this kernel's shader to be read for its size? Not in a game whose shaders do not say it. Counted by the answers: the
    // game makes hundreds of kernels before the first is read (0.5.69 counted the questions, the refused ones too, and never
    // built more than 32 of Path of Exile 2's).
    bool worth_asking() const {
        const uint32_t answers = answers_.load(std::memory_order_relaxed);
        return has_unsaid() || answers < 32 || told_.load(std::memory_order_relaxed) * 4 >= answers;
    }
    void note_answer(bool told) {
        if (told) told_.fetch_add(1, std::memory_order_relaxed);
        answers_.fetch_add(1, std::memory_order_relaxed);
    }

    // May another pipeline be built that no dispatch has asked for? A game may make kernels by the thousand and dispatch a
    // few: Lies of P (0.1.55) made 5600, of the first 483 built it dispatched 25. `used`: of those built, dispatched since.
    bool may_build() const {
        return built_.load(std::memory_order_relaxed) < 256 + 8 * used_.load(std::memory_order_relaxed);
    }
    void note_built() { built_.fetch_add(1, std::memory_order_relaxed); }
    void note_used() { used_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t built() const { return built_.load(std::memory_order_relaxed); }

private:
    struct Seen {
        GroupSize size;
        uint32_t times = 0;
    };
    mutable std::mutex mtx_;
    std::map<GroupClass, std::vector<Seen>> seen_;
    GroupSize unsaid_;
    std::atomic<bool> has_unsaid_{false};
    std::atomic<uint32_t> answers_{0}, told_{0};
    std::atomic<uint64_t> built_{0}, used_{0};
};

}  // namespace machlator::gfx::metal
