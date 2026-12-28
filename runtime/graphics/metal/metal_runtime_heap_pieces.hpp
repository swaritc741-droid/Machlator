#pragma once

// The memory of a placement heap in pieces, where the game has buffers, instead of one allocation as large as the heap
// (metal_runtime_mem_heaps.inl, place_piece). Which buffers share a piece, and what a new one covers, is decided here:
// - a buffer that lies whole inside a live piece gets the piece's bytes at its own place there: two buffers the game put
//   over the same bytes see the same data, as on a Mac;
// - any other gets a new piece. It reaches to the next multiples of kGrain on both sides, as far as no live piece has that
//   room, so the buffers the game puts next to it, or over it later, need no memory of their own. A buffer of kLarge or more
//   gets a piece of exactly its size.
// A piece goes when its last buffer does (leave), or stays for a while (rest, expire): a game that makes a buffer anew at the same
// place every frame gets the same memory back, with what was written there, as on a Mac. A game may keep old buffers alive after it gave their place to others (Cronos: The
// New Dawn, one a frame), which costs nothing on a Mac. Here each of them holds a piece, and new buffers over the edges of
// those need more. So where the live pieces have one and a half times the bytes around a buffer already, the new piece takes
// all of it: every later buffer there finds its place in that one, and the memory stops growing (not for buffers of kLarge
// and more that stay: each has its own).
// Nothing here locks or allocates device memory: Mem is the caller's record of it.
//
// A heap may hold thousands of pieces from 256 bytes to many MiB. They are kept by size class (powers of two) and by offset,
// so a look behind a range goes back no farther than the longest piece of a class can reach.

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>

namespace machlator::gfx::metal {

template <class Mem>
class HeapPieces {
public:
    static constexpr uint64_t kGrain = 128 << 10;
    static constexpr uint64_t kLarge = 1 << 20;
    static constexpr uint64_t kUnit = 256;  // a piece grown to the front begins at a multiple of it: buffers find their alignment

    struct Piece {
        Mem mem{};
        uint64_t at = 0, size = 0;  // the bytes of the heap it stands for
        uint64_t base_bda = 0;      // device address of the heap's offset 0 as this piece has it, 0 = not known yet
        uint32_t bound = 0;         // buffers in it
        uint32_t rests = 0;         // how many times its last buffer went and it stayed
        uint64_t serial = 0;
    };
    struct Range {
        uint64_t at = 0, size = 0;
    };

    // The newest piece that holds the whole range and that `usable` agrees to, or nullptr.
    template <class Usable>
    Piece* find(uint64_t at, uint64_t size, Usable&& usable) const {
        Piece* best = nullptr;
        touching(at, at + size, size, [&](Piece* p) {
            if (p->at <= at && p->at + p->size >= at + size && (!best || p->serial > best->serial) &&
                usable(static_cast<const Piece&>(*p))) best = p;
            return true;
        });
        return best;
    }

    // Whether a live piece has some of the range's bytes.
    bool touches(uint64_t at, uint64_t size) const {
        bool any = false;
        touching(at, at + size, 0, [&](const Piece*) { return !(any = true); });
        return any;
    }

    // What a new piece for this range is to cover; `end` = the heap's.
    Range room(uint64_t at, uint64_t size, uint64_t end) const {
        const uint64_t stop = at + size;
        if (size >= kLarge) return {at, size};
        uint64_t lo = at % kUnit == 0 ? at / kGrain * kGrain : at;
        uint64_t hi = std::max(stop, std::min((stop + kGrain - 1) / kGrain * kGrain, end));
        uint64_t held = 0;
        touching(lo, hi, 0, [&](const Piece* p) {
            held += std::min(hi, p->at + p->size) - std::max(lo, p->at);
            return true;
        });
        if (held * 2 >= (hi - lo) * 3) return {lo, hi - lo};
        if (lo < at) {
            touching(lo, at, 0, [&](const Piece* p) {
                lo = std::max(lo, std::min(p->at + p->size, at));
                return lo < at;
            });
            lo = std::min(at, (lo + kUnit - 1) / kUnit * kUnit);
        }
        if (hi > stop) {
            touching(stop, hi, 0, [&](const Piece* p) {
                hi = std::min(hi, std::max(p->at, stop));
                return hi > stop;
            });
        }
        return {lo, hi - lo};
    }

    // A new piece with nobody in it yet: enter() follows.
    Piece* add(Mem mem, Range r) {
        auto made = std::make_unique<Piece>();
        Piece* const p = made.get();
        p->mem = std::move(mem);
        p->at = r.at;
        p->size = r.size;
        p->serial = ++serial_;
        classes_[class_of(r.size)].emplace(Key{r.at, p->serial}, p);
        pieces_.emplace(p, std::move(made));
        return p;
    }

    static void enter(Piece* p) { ++p->bound; }

    // A buffer leaves its piece. True: it was the last one, the piece is gone and `mem` is the caller's to free.
    bool leave(Piece* p, Mem& mem) {
        const auto it = pieces_.find(p);
        if (it == pieces_.end()) return false;
        if (p->bound > 1) {
            --p->bound;
            return false;
        }
        const auto cls = classes_.find(class_of(p->size));
        cls->second.erase(Key{p->at, p->serial});
        if (cls->second.empty()) classes_.erase(cls);
        mem = std::move(p->mem);
        pieces_.erase(it);
        return true;
    }

    // A buffer leaves its piece, which stays even if it was the last one. True: it was; expire() with the piece's `serial` and
    // `rests` of now takes the piece out later, unless a buffer has come into it by then.
    static bool rest(Piece* p) {
        if (p->bound > 1) {
            --p->bound;
            return false;
        }
        p->bound = 0;
        ++p->rests;
        return true;
    }
    // True: the piece rested ever since, it is gone and `mem` is the caller's to free.
    bool expire(Piece* p, uint64_t serial, uint32_t rests, Mem& mem) {
        const auto it = pieces_.find(p);
        if (it == pieces_.end() || p->serial != serial || p->rests != rests || p->bound != 0) return false;
        return leave(p, mem);
    }

    size_t count() const { return pieces_.size(); }

private:
    using Key = std::pair<uint64_t, uint64_t>;  // offset, serial

    // Every piece of at least `least` bytes with some in [begin, end), until `fn` says false.
    template <class Fn>
    void touching(uint64_t begin, uint64_t end, uint64_t least, Fn&& fn) const {
        for (auto cls = classes_.lower_bound(class_of(least)); cls != classes_.end(); ++cls) {
            const uint64_t longest = uint64_t{1} << cls->first;
            for (auto it = cls->second.lower_bound({begin >= longest ? begin - longest + 1 : 0, 0}); it != cls->second.end(); ++it) {
                Piece* const p = it->second;
                if (p->at >= end) break;
                if (p->at + p->size > begin && !fn(p)) return;
            }
        }
    }

    // Sizes up to 1 << class, and above half of that.
    static uint32_t class_of(uint64_t size) {
        uint32_t c = 0;
        while (c < 63 && (uint64_t{1} << c) < size) ++c;
        return c;
    }

    std::map<uint32_t, std::map<Key, Piece*>> classes_;
    std::unordered_map<const Piece*, std::unique_ptr<Piece>> pieces_;
    uint64_t serial_ = 0;
};

}  // namespace machlator::gfx::metal
