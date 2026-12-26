#pragma once

// Which live buffer holds a GPU address (Metal 4 and indirect command buffers name buffers by address only).
//
// Buffers may lie over one another: a program makes several over one piece of its memory, and those have the same GPU
// addresses. Any of them that reaches far enough is right, one that ends early is not, and one that is being released is no
// answer while another is alive. Up to 0.5.96 the table of all ranges was asked, which keeps one buffer per start address
// and dying ones until their memory goes: an emulator that makes short-lived buffers over its memory pools for its uploads
// lost index buffers that way, and the draws with them (Hogwarts Legacy through nxnative, 2026-12-24: "no buffer holds the
// index buffer"), and bound vertices through a buffer that ended before they did.
//
// `top_` holds the buffers that lie in no other one. Their ends grow with their starts, so the last start at or below an
// address belongs to the one that reaches furthest past it: one step in a tree. The caller locks. No Vulkan here, so
// tests/test_metal_logic runs it on a PC.

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <set>
#include <utility>

namespace machlator::gfx::metal {

template <typename Buffer>
class BufferCover {
public:
    struct Found {
        Buffer* buffer = nullptr;  // null: no live buffer holds the address
        uint64_t base = 0, size = 0;
    };

    // True: it reaches past a buffer an earlier find() may have named, so what callers keep of that one ends too early.
    bool add(uint64_t base, uint64_t size, Buffer* b) {
        if (size == 0 || !b) return false;
        all_.insert_or_assign({base, b}, size);
        return raise(base, size, b);
    }

    // The buffer's release has begun. True: an earlier find() may have named it, so what callers keep of it is void.
    bool remove(uint64_t base, Buffer* b) {
        const auto it = all_.find({base, b});
        if (it == all_.end()) return false;
        const uint64_t end = base + it->second;
        all_.erase(it);
        const bool named = named_.erase(b) != 0;
        const auto top = top_.find(base);
        if (top == top_.end() || top->second.buffer != b) return named;
        top_.erase(top);
        // What only lay under it comes up: those that start inside it.
        for (auto in = all_.lower_bound({base, nullptr}); in != all_.end() && in->first.first < end; ++in) {
            raise(in->first.first, in->second, in->first.second);
        }
        return named;
    }

    // The live buffer that reaches furthest past `addr`.
    Found find(uint64_t addr) const {
        auto it = top_.upper_bound(addr);
        if (it == top_.begin()) return {};
        --it;
        if (addr - it->first >= it->second.size) return {};
        return {it->second.buffer, it->first, it->second.size};
    }

    size_t size() const { return all_.size(); }
    size_t tops() const { return top_.size(); }

private:
    struct Top {
        uint64_t size;
        Buffer* buffer;
    };
    bool raise(uint64_t base, uint64_t size, Buffer* b) {
        const uint64_t end = base + size;
        bool over = false;
        auto after = top_.upper_bound(base);
        if (after != top_.begin()) {
            const auto before = std::prev(after);
            if (before->first + before->second.size >= end) return false;  // it lies in that one
            over = before->first + before->second.size > base;
            if (before->first == base) after = top_.erase(before);
        }
        while (after != top_.end() && after->first + after->second.size <= end) {
            after = top_.erase(after);
            over = true;
        }
        top_.emplace_hint(after, base, Top{size, b});
        named_.insert(b);
        return over;
    }

    std::map<std::pair<uint64_t, Buffer*>, uint64_t> all_;  // every live buffer: start and itself -> size
    std::map<uint64_t, Top> top_;
    std::set<const Buffer*> named_;  // those that are or were in top_
};

}  // namespace machlator::gfx::metal
