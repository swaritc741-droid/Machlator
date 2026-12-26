// Which blocks of heap memory are held ready, and when they go back: runtime/graphics/metal/heap_reserve.hpp.
//   python tests/test_metal_logic/run_metal_logic_test.py heap_reserve

#include "../../runtime/graphics/metal/heap_reserve.hpp"

#include <cstdio>

using machlator::gfx::HeapReserve;
using Key = HeapReserve::Key;

static int g_checks = 0, g_failed = 0;
#define CHECK(c) (++g_checks, (c) ? (void)0 : (void)(++g_failed, std::printf("FAILED line %d: %s\n", __LINE__, #c)))

int main() {
    constexpr uint64_t kMiB = 1ull << 20;
    const Key big{1025 * kMiB, 0}, other{600 * kMiB, 0}, third{512 * kMiB, 1};
    constexpr long kPlenty = 6000;
    std::vector<HeapReserve::Held> out;
    CHECK(HeapReserve::worth_holding(big.size) && !HeapReserve::worth_holding(255 * kMiB));

    {  // Nothing is made before the game asked for a block; then one of that size, once.
        HeapReserve r;
        Key k;
        CHECK(!r.next(kPlenty, k) && !r.looking());
        CHECK(r.take(big, out) == 0 && r.looking());
        CHECK(r.next(kPlenty, k) && k == big);
        CHECK(r.add(k, 11) && r.count() == 1 && r.bytes() == big.size);
        CHECK(!r.next(kPlenty, k) && !r.looking());
        CHECK(r.take(big, out) == 11 && r.count() == 0);  // handed out, and the next one is made
        CHECK(r.next(kPlenty, k) && k == big && out.empty());
        // The same size of another memory type, or another size, is not given.
        CHECK(r.add(k, 12) && r.take({big.size, 1}, out) == 0 && r.take({big.size + 1, 0}, out) == 0);
    }
    {  // Two sizes at most: the block of the one not asked for the longest goes back.
        HeapReserve r;
        Key k;
        out.clear();
        r.take(big, out), CHECK(r.next(kPlenty, k) && r.add(k, 1));
        r.take(other, out), CHECK(r.next(kPlenty, k) && k == other && r.add(k, 2));
        CHECK(out.empty() && r.count() == 2);
        r.take(third, out);
        CHECK(out.size() == 1 && out[0].mem == 1 && r.count() == 1);
        // A block that was being made while its size fell out of the list is refused.
        CHECK(!r.add(big, 3) && r.count() == 1);
        CHECK(!r.add(other, 4) && r.count() == 1);  // one of that size is there
    }
    {  // No room: the block must leave the floor and a margin free, and no answer is no room.
        HeapReserve r;
        Key k;
        r.take(big, out);
        const long least = 1025 + HeapReserve::kFloor + HeapReserve::kMargin;
        CHECK(!r.next(least - 1, k) && !r.looking());
        CHECK(!r.next(kPlenty, k));  // not before the game asks again
        r.take(big, out);
        CHECK(!r.next(-1, k));
        r.take(big, out);
        CHECK(r.next(least, k));
        CHECK(!r.add(k, 0) && !r.looking() && r.count() == 0);  // the allocation failed: not tried over and over
    }
    {  // Memory gets short: one a time, the older size first; all at once when it is dangerous.
        HeapReserve r;
        Key k;
        out.clear();
        r.take(big, out), CHECK(r.next(kPlenty, k) && r.add(k, 1));
        r.take(other, out), CHECK(r.next(kPlenty, k) && r.add(k, 2));
        r.shed(HeapReserve::kFloor, out);
        r.shed(-1, out);
        CHECK(out.empty() && r.count() == 2);
        r.shed(HeapReserve::kFloor - 1, out);
        CHECK(out.size() == 1 && out[0].mem == 1 && r.count() == 1);
        CHECK(!r.next(HeapReserve::kFloor - 1, k));  // and it is not made again right away
        r.shed(HeapReserve::kSevere - 1, out);
        CHECK(out.size() == 2 && r.count() == 0 && r.bytes() == 0);
        CHECK(!r.next(kPlenty, k));
    }
    {  // onTrimMemory.
        HeapReserve r;
        Key k;
        out.clear();
        r.take(big, out), CHECK(r.next(kPlenty, k) && r.add(k, 1));
        r.clear(out);
        CHECK(out.size() == 1 && r.count() == 0 && !r.next(kPlenty, k));
        CHECK(r.take(big, out) == 0 && r.next(kPlenty, k));
    }
    std::printf("heap_reserve_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
