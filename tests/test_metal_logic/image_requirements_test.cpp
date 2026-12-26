// What an image needs, kept by its shape (runtime/graphics/vulkan/image_requirements.hpp) on a PC: a shape is found again
// with the answer it was kept with, every parameter makes another shape, the table does not grow past its limit, and
// several threads may ask and keep at once. Built and run by run_metal_logic_test.py.
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>

#include "../../runtime/graphics/vulkan/image_requirements.hpp"

using namespace machlator::gfx::vk;

static int g_bad = 0;
static int g_checks = 0;
#define CHECK(c)                                                    \
    do {                                                            \
        __atomic_fetch_add(&g_checks, 1, __ATOMIC_RELAXED);         \
        if (!(c)) {                                                 \
            printf("FAILED line %d: %s\n", __LINE__, #c);           \
            __atomic_fetch_add(&g_bad, 1, __ATOMIC_RELAXED);        \
        }                                                           \
    } while (0)

// What a driver would say of a shape: made of all of its parameters, so that a mixed-up answer shows.
static ImageNeeds driver(const ImageShape& s) {
    ImageNeeds n;
    n.size = (uint64_t{s.width} * s.height * s.depth * s.layers * 4 + s.mips * 4096 + s.samples) ^ (uint64_t{s.format} << 40) ^
             (uint64_t{s.usage} << 20) ^ s.flags ^ (s.device << 3) ^ (uint64_t{s.type} << 50) ^ (uint64_t{s.uncompressed} << 60);
    n.alignment = 4096u << (s.format % 3);
    n.memory_types = 1u << (s.usage % 5);
    return n;
}
static bool same(const ImageNeeds& a, const ImageNeeds& b) {
    return a.size == b.size && a.alignment == b.alignment && a.memory_types == b.memory_types;
}

static void one_thread() {
    ImageRequirements r;
    const ImageShape base{0x7100aa00, 1, 37, 1024, 512, 1, 11, 6, 1, 0x16, 0x8, 1};
    ImageNeeds got;
    CHECK(!r.find(base, got));
    CHECK(r.asked() == 1 && r.answered() == 0 && r.shapes() == 0);
    r.keep(base, driver(base));
    CHECK(r.find(base, got) && same(got, driver(base)));
    CHECK(r.answered() == 1 && r.shapes() == 1);
    // Each parameter by itself makes a shape that is not known yet, and none of them disturbs the others' answers.
    ImageShape other[12];
    for (ImageShape& o : other) o = base;
    other[0].device += 0x1000;
    other[1].type = 2;
    other[2].format = 44;
    other[3].width = 1025;
    other[4].height = 513;
    other[5].depth = 2;
    other[6].mips = 10;
    other[7].layers = 1;
    other[8].samples = 4;
    other[9].usage = 0x6;
    other[10].flags = 0;
    other[11].uncompressed = 0;
    for (const ImageShape& o : other) {
        CHECK(!(o == base));
        CHECK(!r.find(o, got));
        r.keep(o, driver(o));
    }
    CHECK(r.shapes() == 13);
    for (const ImageShape& o : other) CHECK(r.find(o, got) && same(got, driver(o)));
    CHECK(r.find(base, got) && same(got, driver(base)));
    // Kept twice: the later answer stands, the table is no larger.
    ImageNeeds changed = driver(base);
    changed.size += 4096;
    r.keep(base, changed);
    CHECK(r.shapes() == 13 && r.find(base, got) && same(got, changed));
}

static void limit() {
    ImageRequirements r;
    ImageNeeds got;
    ImageShape s{1, 1, 37, 1, 1, 1, 1, 1, 1, 0x4, 0, 0};
    for (uint32_t i = 0; i < ImageRequirements::kMost; ++i) {
        s.width = i + 1;
        r.keep(s, driver(s));
    }
    CHECK(r.shapes() == ImageRequirements::kMost);
    s.width = 7;
    r.keep(s, driver(s));  // a known shape at the limit: nothing is thrown away
    CHECK(r.shapes() == ImageRequirements::kMost);
    s.width = ImageRequirements::kMost + 1;
    r.keep(s, driver(s));  // one more: the table starts anew with it
    CHECK(r.shapes() == 1);
    CHECK(r.find(s, got) && same(got, driver(s)));
    s.width = 7;
    CHECK(!r.find(s, got));
    size_t most = 0;
    for (uint32_t i = 0; i < 3 * ImageRequirements::kMost; ++i) {
        s.height = i + 2;
        r.keep(s, driver(s));
        if (r.shapes() > most) most = r.shapes();
    }
    CHECK(most == ImageRequirements::kMost);
}

static ImageRequirements g_shared;
static void* worker(void* arg) {
    const uint32_t me = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    uint32_t seed = 1234567u * (me + 1);
    for (int i = 0; i < 20000; ++i) {
        seed = seed * 1664525u + 1013904223u;
        // Sixty-four shapes all threads share, and some of each thread's own.
        ImageShape s{9, 1, 37 + (seed >> 8) % 4, 1 + (seed >> 12) % 4, 1 + (seed >> 16) % 4, 1, 1, 1, 1, 0x4, 0, 0};
        if ((seed >> 28) == 0) s.layers = 100 + me;
        ImageNeeds got;
        if (g_shared.find(s, got)) {
            CHECK(same(got, driver(s)));
        } else {
            g_shared.keep(s, driver(s));
        }
    }
    return nullptr;
}
static void threads() {
    pthread_t t[6];
    for (uintptr_t i = 0; i < 6; ++i) pthread_create(&t[i], nullptr, worker, reinterpret_cast<void*>(i));
    for (pthread_t& x : t) pthread_join(x, nullptr);
    CHECK(g_shared.shapes() <= 64 + 6 * 64);
    CHECK(g_shared.answered() + g_shared.asked() == 6 * 20000);
    CHECK(g_shared.answered() > g_shared.asked() * 20);  // nearly every question is answered from the table
}

int main() {
    one_thread();
    limit();
    threads();
    printf("image requirements: %d checks, %d failed\n", g_checks, g_bad);
    return g_bad ? 1 : 0;
}
