// Tests of runtime/graphics/metal/metal_runtime_second_view.hpp with a shared file in memory in the place of the graphics driver's
// object: a piece of it at a second address, and the bookkeeping of a virtual pool put together from such pieces.

#include "graphics/metal/metal_runtime_memory_views.hpp"
#include "graphics/metal/metal_runtime_second_view.hpp"

#include <sys/syscall.h>
#include <unistd.h>

#include <cstdio>
#include <random>
#include <vector>

using namespace machlator::gfx::metal;

namespace {

int g_failed = 0, g_checks = 0;
void check(bool ok, int line) {
    ++g_checks;
    if (ok) return;
    std::printf("FAIL line %d\n", line);
    ++g_failed;
}
#define CHECK(x) check((x), __LINE__)

const size_t kPage = static_cast<size_t>(::getpagesize());

int shared_file(size_t size) {
    const int fd = static_cast<int>(::syscall(SYS_memfd_create, "object", 0));
    return fd >= 0 && ::ftruncate(fd, static_cast<off_t>(size)) == 0 ? fd : -1;
}
uint8_t* reserve(size_t len) {
    void* p = ::mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
}
size_t mappings() {
    std::FILE* f = std::fopen("/proc/self/maps", "re");
    size_t n = 0;
    for (int c = 0; f && (c = std::fgetc(f)) != EOF;) n += c == '\n';
    if (f) std::fclose(f);
    return n;
}

void a_piece_at_an_address() {
    // Two objects one behind the other in the descriptor, the second one is ours.
    const size_t size = 16 * kPage;
    const int fd = shared_file(size * 2);
    CHECK(fd >= 0);
    const MemoryObject o{fd, static_cast<off_t>(size), size};
    auto* const own = static_cast<uint8_t*>(::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, o.at));
    for (size_t i = 0; i < 16; ++i) own[i * kPage] = static_cast<uint8_t>(i + 1);
    uint8_t* const pool = reserve(8 * kPage);
    CHECK(map_piece(o, 5 * kPage, 3 * kPage, pool + 2 * kPage, kPage) == pool + 2 * kPage);
    CHECK(pool[2 * kPage] == 6 && pool[3 * kPage] == 7 && pool[4 * kPage] == 8);
    pool[3 * kPage + 9] = 77;
    CHECK(own[6 * kPage + 9] == 77);
    own[7 * kPage + 1] = 78;
    CHECK(pool[4 * kPage + 1] == 78);
    // Both ends of the object, and its whole.
    CHECK(map_piece(o, 0, kPage, pool, kPage) == pool && pool[0] == 1);
    CHECK(map_piece(o, 15 * kPage, kPage, pool + 7 * kPage, kPage) == pool + 7 * kPage && pool[7 * kPage] == 16);
    auto* const anywhere = static_cast<uint8_t*>(map_piece(o, 0, size, nullptr, kPage));
    CHECK(anywhere != MAP_FAILED && anywhere != own && anywhere[15 * kPage] == 16);
    ::munmap(anywhere, size);
    // Refused: past the end, not on pages, no descriptor.
    CHECK(map_piece(o, 15 * kPage, 2 * kPage, pool, kPage) == MAP_FAILED && errno == EINVAL);
    CHECK(map_piece(o, 1, kPage, pool, kPage) == MAP_FAILED);
    CHECK(map_piece({-1, 0, size}, 0, kPage, pool, kPage) == MAP_FAILED);
    CHECK(pool[0] == 1);
    // Nothing is left behind.
    const size_t before = mappings();
    for (int i = 0; i < 50; ++i) CHECK(map_piece(o, 4 * kPage, 2 * kPage, pool + 2 * kPage, kPage) != MAP_FAILED);
    CHECK(mappings() <= before + 20);  // a sanitizer maps memory of its own now and then
    // The object outlives its first mapping for as long as a second one is there.
    ::munmap(own, size);
    ::close(fd);
    CHECK(pool[2 * kPage] == 5);
    ::munmap(pool, 8 * kPage);
}

void a_line_of_the_maps() {
    off_t at = 0;
    const char* const line = "7c1000000-7c1200000 rw-s 004d2000 00:17 1234                          /dev/kgsl-3d0\n";
    CHECK(object_of_line(line, 0x7c1000000, "/dev/kgsl-3d0", at) && at == 0x4d2000);
    CHECK(!object_of_line(line, 0x7c1001000, "/dev/kgsl-3d0", at));
    CHECK(!object_of_line("7c1000000-7c1200000 rw-p 004d2000 00:17 1234 /dev/kgsl-3d0\n", 0x7c1000000, "/dev/kgsl-3d0", at));
    CHECK(!object_of_line("7c1000000-7c1200000 rw-s 00000000 00:01 77 /dmabuf:system\n", 0x7c1000000, "/dev/kgsl-3d0", at));
    CHECK(!object_of_line("7c1000000-7c1200000 rw-p 00000000 00:00 0 \n", 0x7c1000000, "/dev/kgsl-3d0", at));
}

// A console game's pool as the runtime keeps it: pieces of physical memory mapped into a range, replaced and taken away
// again at random. After every step the table must say of every page what is really there.
struct Object {
    int id = 0;
    int views = 0;
    MemoryObject o;
    uint8_t* own = nullptr;
};
void a_pool_of_pieces() {
    using Table = MemoryViewTable<Object>;
    constexpr size_t kObjects = 4, kObjectPages = 32, kPoolPages = 64;
    Table t;
    std::vector<Table::Ptr> objects;
    for (size_t i = 0; i < kObjects; ++i) {
        auto r = std::make_shared<Object>();
        r->id = static_cast<int>(i);
        r->o = {shared_file(kObjectPages * kPage), 0, kObjectPages * kPage};
        r->own = static_cast<uint8_t*>(::mmap(nullptr, r->o.size, PROT_READ | PROT_WRITE, MAP_SHARED, r->o.fd, 0));
        for (size_t p = 0; p < kObjectPages; ++p) {
            r->own[p * kPage] = static_cast<uint8_t>(i + 1);
            r->own[p * kPage + 1] = static_cast<uint8_t>(p);
        }
        const auto at = reinterpret_cast<uintptr_t>(r->own);
        t.add(at, at + r->o.size, r);
        objects.push_back(r);
    }
    uint8_t* const pool = reserve(kPoolPages * kPage);
    const auto base = reinterpret_cast<uintptr_t>(pool);
    std::vector<int> want(kPoolPages, -1);  // object * 100 + page
    std::mt19937 rnd(7);
    const auto drop = [&](uintptr_t lo, uintptr_t hi) {
        for (const auto& e : t.touching(lo, hi)) t.cut(e.start, lo, hi);
    };
    for (int step = 0; step < 600; ++step) {
        const size_t n = 1 + rnd() % 12, at = rnd() % (kPoolPages - n + 1);
        const uintptr_t lo = base + at * kPage, hi = lo + n * kPage;
        drop(lo, hi);
        if (rnd() % 4 == 0) {
            CHECK(::mmap(pool + at * kPage, n * kPage, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED);
            for (size_t p = 0; p < n; ++p) want[at + p] = -1;
        } else {
            const auto& r = objects[rnd() % kObjects];
            const size_t from = rnd() % (kObjectPages - n + 1);
            CHECK(map_piece(r->o, from * kPage, n * kPage, pool + at * kPage, kPage) != MAP_FAILED);
            t.add_view(lo, hi, r, from * kPage);
            for (size_t p = 0; p < n; ++p) want[at + p] = r->id * 100 + static_cast<int>(from + p);
        }
        size_t seen = 0;
        for (const auto& e : t.pieces(base, base + kPoolPages * kPage)) {
            for (uintptr_t a = e.start; a < e.end; a += kPage, ++seen) {
                const int w = want[(a - base) / kPage];
                if (!e.region) {
                    CHECK(w == -1);
                    continue;
                }
                const auto* const p = reinterpret_cast<const uint8_t*>(a);
                const uint64_t off = e.offset + (a - e.start);
                CHECK(w == e.region->id * 100 + static_cast<int>(off / kPage));
                CHECK(p[0] == e.region->id + 1 && p[1] == off / kPage);
            }
        }
        CHECK(seen == kPoolPages);
        int views = 0;
        for (const auto& r : objects) views += r->views;
        CHECK(static_cast<size_t>(views) == t.size());
    }
    drop(base, base + kPoolPages * kPage);
    for (const auto& r : objects) CHECK(r->views == 1);
    ::munmap(pool, kPoolPages * kPage);
    for (const auto& r : objects) {
        ::munmap(r->own, r->o.size);
        ::close(r->o.fd);
    }
}

}  // namespace

int main() {
    a_piece_at_an_address();
    a_line_of_the_maps();
    a_pool_of_pieces();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
