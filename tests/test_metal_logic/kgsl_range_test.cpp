// One GPU address range with memory put under it piece by piece: kgsl_range.hpp, against a kernel of our own that keeps the
// rules of Qualcomm's (virtual buffer objects, references, numbers used again).
#include <algorithm>
#include <cstdio>
#include <map>
#include <thread>
#include <utility>
#include <vector>

#include "graphics/vulkan/kgsl_range.hpp"

namespace kgsl = machlator::gfx::vk::kgsl;

static int g_ok = 0, g_fail = 0;
static void check(bool ok, const char* what) {
    ok ? ++g_ok : ++g_fail;
    if (!ok) std::printf("FAIL: %s\n", what);
}

struct FakeKernel {
    struct Object {
        uint64_t size = 0, addr = 0, flags = 0;
        bool range = false, freed = false;
        int refs = 1;                                                  // its owner's and one for each place it is bound at
        std::map<uint64_t, std::pair<uint64_t, uint32_t>> bound;  // offset -> (length, child)
    };
    std::map<uint32_t, Object> objects;
    uint64_t next = 0x100000;
    int interrupted = 0, calls = 0;
    bool no_address = false;

    int fail(int e) {
        errno = e;
        return -1;
    }
    uint32_t add(Object o) {
        uint32_t id = 1;
        while (objects.count(id)) ++id;  // the lowest free number, as the kernel's table
        const uint64_t align = uint64_t{1} << std::max<uint64_t>(12, (o.flags >> 16) & 0xFF);
        next = (next + align - 1) / align * align;
        o.addr = next;
        next += o.size;
        objects[id] = o;
        return id;
    }
    void put(uint32_t id) {
        Object& o = objects.at(id);
        if (--o.refs) return;
        const auto bound = o.bound;
        objects.erase(id);
        for (const auto& [at, b] : bound) put(b.second);
    }
    int operator()(int fd, unsigned long request, void* arg) {
        ++calls;
        if (fd != 5) return fail(EBADF);
        if (interrupted > 0) return --interrupted, fail(EINTR);
        if (request == kgsl::kGpuobjAlloc) {
            auto* a = static_cast<kgsl::GpuobjAlloc*>(arg);
            if ((a->flags & kgsl::kMemVirtual) == 0) {
                a->id = add({a->size, 0, a->flags, false, false, 1, {}});
                a->mmapsize = a->size;
                return 0;
            }
            // A range takes neither a cache mode nor a CPU map (gpumem_alloc_vbo_entry).
            if ((a->flags & (0x0C000000u | 1u << 28 | 1u << 24 | 1ull << 31))) return fail(EINVAL);
            a->id = add({a->size, 0, a->flags, true, false, 1, {}});
            return 0;
        }
        if (request == kgsl::kGpumemAllocId) {
            auto* a = static_cast<kgsl::GpumemAllocId*>(arg);
            a->id = add({a->size, 0, a->flags, false, false, 1, {}});
            a->mmapsize = a->size;
            a->gpuaddr = objects.at(a->id).addr;
            return 0;
        }
        if (request == kgsl::kGpumemGetInfo) {
            auto* i = static_cast<kgsl::GpumemGetInfo*>(arg);
            if (!objects.count(i->id)) return fail(EINVAL);
            i->gpuaddr = no_address ? 0 : objects.at(i->id).addr;
            return 0;
        }
        if (request == kgsl::kGpumemFreeId) {
            auto* f = static_cast<kgsl::GpumemFreeId*>(arg);
            if (!objects.count(f->id) || objects.at(f->id).freed) return fail(EINVAL);
            objects.at(f->id).freed = true;
            put(f->id);
            return 0;
        }
        if (request == kgsl::kGpumemBindRanges) {
            auto* q = static_cast<kgsl::BindRanges*>(arg);
            if (!objects.count(q->id) || !objects.at(q->id).range) return fail(EINVAL);
            if (q->ranges_size != sizeof(kgsl::BindRange) || q->ranges_nents == 0) return fail(EINVAL);
            const auto* r = reinterpret_cast<const kgsl::BindRange*>(static_cast<uintptr_t>(q->ranges));
            for (uint32_t i = 0; i < q->ranges_nents; ++i) {
                Object& t = objects.at(q->id);
                if (!objects.count(r[i].child_id) || objects.at(r[i].child_id).range) return fail(ENOENT);
                if (r[i].length == 0 || r[i].target_offset + r[i].length > t.size) return fail(EINVAL);
                if (r[i].op == kgsl::kOpUnbind) {
                    auto it = t.bound.find(r[i].target_offset);
                    if (it != t.bound.end() && it->second.second == r[i].child_id) {
                        t.bound.erase(it);
                        put(r[i].child_id);
                    }
                    continue;
                }
                if (r[i].op != kgsl::kOpBind || r[i].child_offset + r[i].length > objects.at(r[i].child_id).size) return fail(EINVAL);
                ++objects.at(r[i].child_id).refs;
                if (auto it = t.bound.find(r[i].target_offset); it != t.bound.end()) {
                    const uint32_t old = it->second.second;
                    t.bound.erase(it);
                    put(old);
                }
                objects.at(q->id).bound[r[i].target_offset] = {r[i].length, r[i].child_id};
            }
            return 0;
        }
        return fail(ENOTTY);
    }
    uint32_t at(uint32_t range, uint64_t off) const {
        const auto& b = objects.at(range).bound;
        const auto it = b.find(off);
        return it == b.end() ? 0 : it->second.second;
    }
};

constexpr uint64_t kPiece = 256 * 1024;

static kgsl::GpumemAllocId asked(uint64_t size) {
    kgsl::GpumemAllocId a{};
    a.size = size;
    a.flags = 3u << 26 | 16u << 16;  // as Turnip asks for memory: a cache mode and an alignment
    return a;
}

static int watched(FakeKernel& k, kgsl::AllocWatch& w, int fd, kgsl::GpumemAllocId& a) {
    return kgsl::watched_alloc(k, w, fd, kgsl::kGpumemAllocId, a);
}

int main() {
    {   // The driver's allocation becomes a range, its next one is memory again.
        FakeKernel k;
        kgsl::AllocWatch w{};
        w.as_range = true;
        kgsl::GpumemAllocId a = asked(64 << 20);
        check(watched(k, w, 5, a) == 0, "a range is made");
        check(w.seen == 1 && w.range && w.fd == 5 && w.id == a.id && w.gpuaddr == a.gpuaddr && w.size == 64 << 20, "the watch knows it");
        check(k.objects.at(a.id).range && k.objects.at(a.id).size == 64 << 20, "the kernel's object is a range of the size asked for");
        check(a.gpuaddr != 0 && a.gpuaddr % (1 << 20) == 0, "it begins at a whole MiB");
        check(a.mmapsize == 4096, "the driver does not count it as memory");

        kgsl::AllocWatch p{};
        kgsl::GpumemAllocId b = asked(kPiece);
        check(watched(k, p, 5, b) == 0 && p.seen == 1 && !p.range && p.id == b.id, "a piece is ordinary memory, its number known");
        check(b.mmapsize == kPiece && k.objects.at(b.id).flags == (3u << 26 | 16u << 16), "it is asked for as the driver did");

        // Bound, replaced, taken out.
        check(kgsl::bind_child(k, 5, w.id, 3 * kPiece, b.id, kPiece) && k.at(w.id, 3 * kPiece) == b.id, "the piece is bound at its place");
        kgsl::GpumemAllocId c = asked(kPiece);
        check(watched(k, p, 5, c) == 0 && p.seen == 2, "another one");
        check(kgsl::bind_child(k, 5, w.id, 3 * kPiece, c.id, kPiece) && k.at(w.id, 3 * kPiece) == c.id, "it takes the place of the first");
        check(kgsl::unbind_child(k, 5, w.id, 3 * kPiece, b.id, kPiece) && k.at(w.id, 3 * kPiece) == c.id,
              "the first one's late unbinding leaves the new one there");
        kgsl::GpumemFreeId f{b.id, 0};
        check(k(5, kgsl::kGpumemFreeId, &f) == 0 && !k.objects.count(b.id), "the first one is freed for good");

        // The range goes first: what is still bound goes on until its own end, then its memory is free.
        f.id = w.id;
        check(k(5, kgsl::kGpumemFreeId, &f) == 0 && !k.objects.count(w.id), "the range is gone");
        check(k.objects.count(c.id) == 1 && k.objects.at(c.id).refs == 1, "its last piece is only its owner's");
        // Its number belongs to another heap's range now, with a piece at the same place.
        kgsl::AllocWatch w2{};
        w2.as_range = true;
        kgsl::GpumemAllocId a2 = asked(64 << 20), d = asked(kPiece);
        check(watched(k, w2, 5, a2) == 0 && watched(k, p, 5, d) == 0, "a new range and a piece for it");
        check(kgsl::bind_child(k, 5, w2.id, 3 * kPiece, d.id, kPiece), "bound");
        kgsl::unbind_child(k, 5, w.id, 3 * kPiece, c.id, kPiece);
        check(k.at(w2.id, 3 * kPiece) == d.id, "a late unbinding into a range that took the number harms nothing");
        f.id = c.id;
        check(k(5, kgsl::kGpumemFreeId, &f) == 0 && !k.objects.count(c.id), "and the old piece is freed");
    }
    {   // A piece freed while bound keeps its memory: why it is unbound first.
        FakeKernel k;
        kgsl::AllocWatch w{};
        w.as_range = true;
        kgsl::GpumemAllocId a = asked(1 << 20), b = asked(kPiece);
        watched(k, w, 5, a);
        w.as_range = false;
        watched(k, w, 5, b);
        kgsl::bind_child(k, 5, a.id, 0, b.id, kPiece);
        kgsl::GpumemFreeId f{b.id, 0};
        k(5, kgsl::kGpumemFreeId, &f);
        check(k.objects.count(b.id) == 1, "freed while bound: the memory stays");
        f.id = a.id;
        k(5, kgsl::kGpumemFreeId, &f);
        check(k.objects.empty(), "until the range goes");
    }
    {   // A driver that asks with GPUOBJ_ALLOC, whose flags have more than 32 bits.
        FakeKernel k;
        kgsl::AllocWatch w{};
        w.as_range = true;
        kgsl::GpuobjAlloc a{};
        a.size = 8 << 20;
        a.flags = 1ull << 33 | 3u << 26 | 16u << 16;  // a guard page, a cache mode, an alignment
        check(kgsl::watched_alloc(k, w, 5, kgsl::kGpuobjAlloc, a) == 0 && w.range && w.seen == 1 && w.id == a.id, "the other call: a range");
        check(k.objects.at(a.id).range && a.mmapsize == 4096 && w.gpuaddr == k.objects.at(a.id).addr, "as with the first");
        kgsl::GpumemGetInfo info{};
        info.id = a.id;
        check(k(5, kgsl::kGpumemGetInfo, &info) == 0 && info.gpuaddr == w.gpuaddr, "the driver finds its address");
        w.as_range = false;
        kgsl::GpuobjAlloc b{};
        b.size = kPiece;
        b.flags = 1ull << 33 | 3u << 26 | 16u << 16;
        check(kgsl::watched_alloc(k, w, 5, kgsl::kGpuobjAlloc, b) == 0 && !w.range && w.seen == 2 && w.id == b.id && w.size == kPiece &&
                  b.mmapsize == kPiece && k.objects.at(b.id).flags == b.flags, "and a piece as the driver asked for it");
        check(kgsl::bind_child(k, 5, a.id, kPiece, b.id, kPiece) && k.at(a.id, kPiece) == b.id, "bound");
    }
    {   // Refusals.
        FakeKernel k;
        kgsl::AllocWatch w{};
        w.as_range = true;
        k.no_address = true;
        kgsl::GpumemAllocId a = asked(1 << 20);
        errno = 0;
        check(watched(k, w, 5, a) != 0 && errno == ENOMEM && !w.range && w.id == 0, "a range without an address is refused");
        check(k.objects.empty(), "and not left behind");
        k.no_address = false;
        k.interrupted = 2;
        check(watched(k, w, 5, a) == 0 && w.range, "an interrupted call is made again");
        check(!kgsl::bind_child(k, 5, a.id, 0, 99, kPiece) && errno == ENOENT, "no such piece");
        kgsl::GpumemAllocId b = asked(kPiece);
        w.as_range = false;
        watched(k, w, 5, b);
        const uint32_t before = w.seen;
        k.interrupted = 2;
        kgsl::GpumemAllocId c = asked(kPiece);
        check(watched(k, w, 5, c) == 0 && w.seen == before + 1 && w.id == c.id, "an interrupted piece is one allocation");
        check(!kgsl::bind_child(k, 5, a.id, 1 << 20, b.id, kPiece), "past the end of the range");
        check(watched(k, w, 4, b) != 0 && errno == EBADF, "the kernel's own refusal reaches the driver");
        kgsl::GpumemAllocId big = asked(1 << 20);
        big.flags = 21u << 16;
        w.as_range = true;
        check(watched(k, w, 5, big) == 0 && big.gpuaddr % (2 << 20) == 0, "a larger alignment is kept");
    }
    {   // One watch a thread.
        kgsl::AllocWatches w{};
        kgsl::AllocWatch a{}, b{};
        check(kgsl::find_watch(w, 1) == nullptr, "none at first");
        check(kgsl::set_watch(w, 1, &a) && kgsl::set_watch(w, 2, &b), "two threads");
        check(kgsl::find_watch(w, 1) == &a && kgsl::find_watch(w, 2) == &b && kgsl::find_watch(w, 3) == nullptr, "each finds its own");
        kgsl::clear_watch(w, 1);
        kgsl::clear_watch(w, 7);
        check(kgsl::find_watch(w, 1) == nullptr && kgsl::find_watch(w, 2) == &b && w.count == 1, "one gone, the other stays");
        kgsl::clear_watch(w, 2);
        int set = 0;
        for (int i = 1; i <= kgsl::AllocWatches::kSlots + 1; ++i) set += kgsl::set_watch(w, i, &a);
        check(set == kgsl::AllocWatches::kSlots, "no more than there are places");
        for (int i = 1; i <= kgsl::AllocWatches::kSlots; ++i) kgsl::clear_watch(w, i);
        check(w.count == 0, "all given back");

        std::vector<std::thread> many;
        int wrong = 0;
        for (int t = 1; t <= 8; ++t) {
            many.emplace_back([&w, &wrong, t] {
                kgsl::AllocWatch mine{};
                for (int i = 0; i < 20000; ++i) {
                    if (!kgsl::set_watch(w, t, &mine) || kgsl::find_watch(w, t) != &mine) __atomic_add_fetch(&wrong, 1, __ATOMIC_RELAXED);
                    kgsl::clear_watch(w, t);
                    if (kgsl::find_watch(w, t) != nullptr) __atomic_add_fetch(&wrong, 1, __ATOMIC_RELAXED);
                }
            });
        }
        for (auto& t : many) t.join();
        check(wrong == 0 && w.count == 0, "eight threads at once");
    }
    std::printf("kgsl_range: %d ok, %d failed\n", g_ok, g_fail);
    return g_fail != 0;
}
