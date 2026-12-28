// A placement heap's memory in pieces (metal_runtime_heap_pieces.hpp) on a PC: which buffers share memory and what a new piece
// covers, against a plain search through every live piece; that two buffers over the same bytes see the same memory; that all of
// it goes back; and a game's plan (heaps of 1 GiB, tens of thousands of small buffers), also one that never lets go of some old
// buffers. Run by run_metal_logic_test.py.
#include "graphics/metal/metal_runtime_heap_pieces.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <map>
#include <random>
#include <vector>

namespace {

int g_bad = 0;
#define CHECK(c)                                               \
    do {                                                       \
        if (!(c)) {                                            \
            std::printf("FAILED line %d: %s\n", __LINE__, #c); \
            ++g_bad;                                           \
        }                                                      \
    } while (0)

// Device memory as the test sees it: an address of its own for every piece.
struct Mem {
    uint64_t base = 0, bytes = 0;
    uint32_t type = 0;
};
using Pieces = machlator::gfx::metal::HeapPieces<Mem>;

struct Device {
    uint64_t next = 1 << 20, alive = 0, most = 0;
    Mem make(uint64_t size, uint32_t type) {
        Mem m{next, size, type};
        next += (size + 255) / 256 * 256;
        alive += size;
        most = std::max(most, alive);
        return m;
    }
    void free(const Mem& m) { alive -= m.bytes; }
};

struct Buffer {
    Pieces::Piece* piece = nullptr;
    uint64_t at = 0, size = 0, address = 0;
};

// What place_piece() does in the runtime.
Buffer place(Pieces& pieces, Device& dev, uint64_t at, uint64_t size, uint32_t type, uint64_t end, bool* made = nullptr) {
    Pieces::Piece* p = pieces.find(at, size, [&](const Pieces::Piece& x) { return x.mem.type == type; });
    if (made) *made = !p;
    if (!p) {
        const Pieces::Range r = pieces.room(at, size, end);
        p = pieces.add(dev.make(r.size, type), r);
    }
    Pieces::enter(p);
    return {p, at, size, p->mem.base + (at - p->at)};
}
void drop(Pieces& pieces, Device& dev, const Buffer& b) {
    Mem m;
    if (pieces.leave(b.piece, m)) dev.free(m);
}

void test_rules() {
    constexpr uint64_t G = Pieces::kGrain, kEnd = 64 << 20;
    Pieces h;
    Device dev;
    bool made = false;
    const Buffer a = place(h, dev, 5 * G + 0x1000, 0x1000, 1, kEnd, &made);
    CHECK(made && a.piece->at == 5 * G && a.piece->size == G);  // up to the grain on both sides
    // The same bytes, a part of them, and a neighbour: the first buffer's memory at the right place.
    const Buffer same = place(h, dev, a.at, 0x1000, 1, kEnd, &made);
    CHECK(!made && same.address == a.address);
    const Buffer part = place(h, dev, a.at + 0x800, 0x100, 1, kEnd, &made);
    CHECK(!made && part.address == a.address + 0x800);
    const Buffer next = place(h, dev, a.at + 0x1000, 0x100, 1, kEnd, &made);
    CHECK(!made && next.address == a.address + 0x1000);
    CHECK(h.touches(a.at, 1) && h.touches(6 * G - 1, 10) && !h.touches(6 * G, 10) && !h.touches(5 * G - 1, 1));
    // Over the piece's end: a piece of its own that begins where it does, for the old one has the rest on that side.
    const Buffer over = place(h, dev, 6 * G - 0x100, 0x200, 1, kEnd, &made);
    CHECK(made && over.piece->at == 6 * G - 0x100 && over.piece->size == G + 0x100);
    // Two pieces hold this range now: the newer one is taken.
    const Buffer newest = place(h, dev, 6 * G - 0x80, 0x10, 1, kEnd, &made);
    CHECK(!made && newest.piece == over.piece && newest.address == over.address + 0x80);
    // Another memory type shares nothing.
    const Buffer other = place(h, dev, a.at, 0x10, 2, kEnd, &made);
    CHECK(made && other.piece->at == a.at && other.piece->size == 0x10);
    // A large buffer has a piece of exactly its size; a piece ends at the heap's end; an odd offset is not grown to the front.
    const Buffer large = place(h, dev, 20 * G + 0x300, Pieces::kLarge, 1, kEnd, &made);
    CHECK(made && large.piece->at == 20 * G + 0x300 && large.piece->size == Pieces::kLarge);
    const Buffer last = place(h, dev, 60 * G + 0x100, 0x100, 1, 60 * G + 0x280, &made);
    CHECK(made && last.piece->at == 60 * G && last.piece->size == 0x280);
    const Buffer past = place(h, dev, 61 * G, 0x500, 1, 61 * G + 0x480, &made);  // its requirement reaches over the end
    CHECK(made && past.piece->at == 61 * G && past.piece->size == 0x500);
    const Buffer odd = place(h, dev, 70 * G + 0x10, 0x10, 1, kEnd, &made);
    CHECK(made && odd.piece->at == 70 * G + 0x10 && odd.piece->size == G - 0x10);
    // The first buffer goes, its memory stays for the ones in it.
    const uint64_t alive = dev.alive;
    drop(h, dev, a);
    drop(h, dev, same);
    drop(h, dev, next);
    CHECK(dev.alive == alive);
    drop(h, dev, part);
    CHECK(dev.alive == alive - G);
    for (const Buffer& b : {over, newest, other, large, last, past, odd}) drop(h, dev, b);
    CHECK(dev.alive == 0 && h.count() == 0);
}

// A piece that stays after its last buffer, until expire().
void test_rest() {
    constexpr uint64_t M = 1 << 20, kEnd = 1664 * M;
    Pieces h;
    Device dev;
    Mem m;
    bool made = false;
    const Buffer a = place(h, dev, 32 * M, 16 * M, 1, kEnd, &made);
    const Buffer inside = place(h, dev, 40 * M, M, 1, kEnd, &made);
    CHECK(!made && !Pieces::rest(inside.piece) && Pieces::rest(a.piece) && h.count() == 1);
    const uint64_t serial = a.piece->serial;
    const uint32_t rests = a.piece->rests;
    // The next buffer at its place has its memory, and nothing asked for before that takes it away.
    const Buffer b = place(h, dev, 32 * M, 16 * M, 1, kEnd, &made);
    CHECK(!made && b.address == a.address && !h.expire(a.piece, serial, rests, m));
    CHECK(Pieces::rest(b.piece) && !h.expire(b.piece, serial, rests, m) && !h.expire(b.piece, serial + 1, rests + 1, m) && h.count() == 1);
    CHECK(h.expire(b.piece, serial, rests + 1, m) && h.count() == 0);
    dev.free(m);
    CHECK(dev.alive == 0 && !h.expire(b.piece, serial, rests + 1, m));  // gone: the pointer is only looked for

    // Two buffers of 16 MiB made anew each frame at places that go round, each gone two frames later; what was written into
    // one is there for the next at its place, and other buffers come and go meanwhile.
    struct Rest {
        Pieces::Piece* piece;
        uint64_t serial;
        uint32_t rests;
        int frame;
    };
    std::vector<Rest> resting;
    std::vector<std::pair<Buffer, int>> live;
    std::map<uint64_t, uint64_t> address_of;
    int pieces_made = 0;
    const auto leave = [&](const Buffer& x, int frame) {
        if (Pieces::rest(x.piece)) resting.push_back({x.piece, x.piece->serial, x.piece->rests, frame});
    };
    for (int frame = 0; frame < 600; ++frame) {
        for (int k = 0; k < 2; ++k) {
            const uint64_t at = static_cast<uint64_t>((frame * 2 + k) % 8) * 16 * M;
            const Buffer x = place(h, dev, at, 16 * M, 1, kEnd, &made);
            pieces_made += made;
            CHECK(frame < 4 ? made : !made && address_of[at] == x.address);
            address_of[at] = x.address;
            live.push_back({x, frame});
        }
        live.push_back({place(h, dev, 256 * M + static_cast<uint64_t>(frame % 7) * 4096, 4096, 1, kEnd), frame});
        while (!live.empty() && live.front().second + 2 <= frame) {
            leave(live.front().first, frame);
            live.erase(live.begin());
        }
        while (!resting.empty() && resting.front().frame + 4 <= frame) {
            const Rest r = resting.front();
            resting.erase(resting.begin());
            if (h.expire(r.piece, r.serial, r.rests, m)) dev.free(m);
        }
    }
    CHECK(pieces_made == 8 && dev.most <= 130 * M);
    for (const auto& [x, frame] : live) leave(x, frame);
    for (const Rest& r : resting) {
        if (h.expire(r.piece, r.serial, r.rests, m)) dev.free(m);
    }
    CHECK(dev.alive == 0 && h.count() == 0);
}

void test_against_search(uint32_t seed) {
    std::mt19937_64 rng(seed);
    Pieces h;
    Device dev;
    std::vector<Buffer> live;
    std::vector<Pieces::Piece*> pieces;
    const uint64_t kHeap = 16 << 20;
    uint64_t n_shared = 0, n_grown = 0, n_exact = 0, n_over = 0, n_piled = 0;
    for (int step = 0; step < 30000; ++step) {
        if (!live.empty() && (rng() % 100 < 48 || live.size() > 40)) {
            const size_t i = rng() % live.size();
            Pieces::Piece* const p = live[i].piece;
            const bool last = std::count_if(live.begin(), live.end(), [&](const Buffer& b) { return b.piece == p; }) == 1;
            Mem m;
            const bool gone = h.leave(p, m);
            CHECK(gone == last);
            if (gone) {
                dev.free(m);
                std::erase(pieces, p);
            }
            live[i] = live.back();
            live.pop_back();
            continue;
        }
        const uint64_t size = 1 + rng() % (uint64_t{1} << (4 + rng() % 18));
        uint64_t at = rng() % 4 == 0 && !live.empty() ? live[rng() % live.size()].at : rng() % kHeap;
        if (rng() % 4) at = at / 256 * 256;
        if (at + size > kHeap) at = 0;
        const uint32_t type = rng() % 8 == 0 ? 2 : 1;
        // The answer by looking at every live piece.
        const Pieces::Piece* want = nullptr;
        bool touched = false;
        for (const Pieces::Piece* p : pieces) {
            if (p->at >= at + size || p->at + p->size <= at) continue;
            touched = true;
            if (p->mem.type == type && p->at <= at && p->at + p->size >= at + size && (!want || p->serial > want->serial)) want = p;
        }
        CHECK(h.touches(at, size) == touched);
        bool made = false;
        const Buffer b = place(h, dev, at, size, type, kHeap, &made);
        const Pieces::Piece& p = *b.piece;
        bool piled = false;
        CHECK(made == (want == nullptr));
        CHECK(made || b.piece == want);
        CHECK(p.at <= at && p.at + p.size >= at + size && p.at + p.size <= kHeap);
        CHECK(b.address == p.mem.base + (at - p.at) && p.mem.bytes == p.size);
        if (made) {
            const uint64_t lo = at % 256 ? at : at / Pieces::kGrain * Pieces::kGrain;
            const uint64_t hi = std::max(at + size, std::min(kHeap, (at + size + Pieces::kGrain - 1) / Pieces::kGrain * Pieces::kGrain));
            uint64_t front = lo, back = hi, held = 0;  // how far the room around the buffer is nobody's, what is held of all of it
            for (const Pieces::Piece* q : pieces) {
                const uint64_t qe = q->at + q->size;
                if (q->at < hi && qe > lo) held += std::min(hi, qe) - std::max(lo, q->at);
                if (q->at < at) front = std::max(front, std::min(qe, at));
                if (qe > at + size) back = std::min(back, std::max(q->at, at + size));
            }
            piled = size < Pieces::kLarge && held * 2 >= (hi - lo) * 3;
            if (size >= Pieces::kLarge) {
                CHECK(p.at == at && p.size == size);
            } else if (piled) {
                CHECK(p.at == lo && p.at + p.size == hi);
            } else {
                CHECK(p.at == (at % 256 ? at : std::min(at, (front + 255) / 256 * 256)) && p.at + p.size == back);
            }
            pieces.push_back(b.piece);
        }
        ++(!made ? n_shared : piled ? n_piled : p.size == size ? n_exact : touched ? n_over : n_grown);
        live.push_back(b);
        CHECK(h.count() == pieces.size());
    }
    for (const Buffer& b : live) drop(h, dev, b);
    CHECK(dev.alive == 0 && h.count() == 0);
    std::printf("search %u: %llu in a live piece, new ones: %llu grown, %llu over a part of others, %llu of the buffer's size, "
                "%llu over all that piled up\n", seed, static_cast<unsigned long long>(n_shared), static_cast<unsigned long long>(n_grown),
                static_cast<unsigned long long>(n_over), static_cast<unsigned long long>(n_exact), static_cast<unsigned long long>(n_piled));
    CHECK(n_shared > 500 && n_grown > 200 && n_exact > 200 && n_over > 200 && n_piled > 100);  // every way was taken
}

// The game's own plan of its heap: the first place that is free.
struct Plan {
    std::map<uint64_t, uint64_t> free;
    explicit Plan(uint64_t size) { free[0] = size; }
    bool take(uint64_t size, uint64_t& at) {
        for (auto it = free.begin(); it != free.end(); ++it) {
            if (it->second < size) continue;
            at = it->first;
            const uint64_t rest = it->second - size;
            free.erase(it);
            if (rest) free[at + size] = rest;
            return true;
        }
        return false;
    }
    void give(uint64_t at, uint64_t size) {
        auto next = free.lower_bound(at);
        if (next != free.begin()) {
            const auto prev = std::prev(next);
            if (prev->first + prev->second == at) {
                at = prev->first;
                size += prev->second;
                free.erase(prev);
            }
        }
        if (next != free.end() && at + size == next->first) {
            size += next->second;
            free.erase(next);
        }
        free[at] = size;
    }
};

// `keep` of 1000 buffers stay alive when the game gives their place to others; `large`: a few of 16 MiB among them.
void test_plan(const char* name, size_t want, int steps, bool large, uint32_t keep, double most_over) {
    std::mt19937_64 rng(7);
    const uint64_t kHeap = uint64_t{1} << 30;
    Pieces h;
    Device dev;
    Plan plan(kHeap);
    std::vector<Buffer> live, kept;
    uint64_t bytes = 0, kept_bytes = 0, reach = 0;
    std::chrono::steady_clock::duration spent{};
    for (int step = 0; step < steps; ++step) {
        const uint64_t size = large && step % 5000 == 0 ? 16 << 20 : uint64_t{256} << rng() % 9;
        uint64_t at = 0;
        const bool fits = plan.take(size, at);
        CHECK(fits);
        if (!fits) break;
        reach = std::max(reach, at + size);
        const auto t0 = std::chrono::steady_clock::now();
        live.push_back(place(h, dev, at, size, 1, kHeap));
        spent += std::chrono::steady_clock::now() - t0;
        bytes += size;
        if (live.size() <= want) continue;
        const size_t i = rng() % live.size();
        bytes -= live[i].size;
        plan.give(live[i].at, live[i].size);
        if (rng() % 1000 < keep) {
            kept.push_back(live[i]);
            kept_bytes += live[i].size;
        } else {
            drop(h, dev, live[i]);
        }
        live[i] = live.back();
        live.pop_back();
    }
    const auto mib = [](uint64_t b) { return static_cast<double>(b) / (1 << 20); };
    std::printf("%s: %zu buffers of %.0f MiB alive (and %zu of %.0f MiB kept) within %.0f MiB of the heap, in %zu pieces of %.0f MiB, "
                "%.2f us a buffer\n", name, live.size(), mib(bytes), kept.size(), mib(kept_bytes), mib(reach), h.count(), mib(dev.alive),
                std::chrono::duration<double, std::micro>(spent).count() / steps);
    CHECK(static_cast<double>(dev.alive) <= most_over * static_cast<double>(reach));
    for (const Buffer& b : live) drop(h, dev, b);
    for (const Buffer& b : kept) drop(h, dev, b);
    CHECK(dev.alive == 0 && h.count() == 0);
}

}  // namespace

int main() {
    test_rules();
    test_rest();
    for (uint32_t seed = 1; seed <= 6; ++seed) test_against_search(seed);
    test_plan("a world", 25000, 200000, true, 0, 1.1);
    test_plan("uploads", 600, 100000, true, 0, 1.1);
    // Small buffers that are never released cost a few times the part of the heap they were in, however many they get.
    test_plan("uploads, one of 25 kept", 600, 100000, false, 40, 4);
    test_plan("uploads, one of 25 kept, longer", 600, 400000, false, 40, 4);
    std::printf(g_bad ? "heap_pieces: %d FAILED\n" : "heap_pieces: PASSED\n", g_bad);
    return g_bad ? 1 : 0;
}
