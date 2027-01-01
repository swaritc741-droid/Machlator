#include "heap_census.hpp"

#include <pthread.h>
#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <iterator>

#include "call_stacks.hpp"

// Everything here runs inside malloc and free: no allocation, no thread_local (call_stacks.hpp says why), leaf locks only.
namespace machlator::core::heap_census {
namespace {

constexpr uint32_t kFrames = static_cast<uint32_t>(std::size(Holder{}.pc));
constexpr size_t kShards = 64, kPlaces = 8192;  // written-down blocks: 512 Ki, 8 MiB when all are in use

struct Block {
    uintptr_t p;    // 0: a free place
    uint32_t size;  // saturated
    uint32_t stack;
};
struct Shard {
    pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
    size_t used = 0;
};
struct Sum {
    std::atomic<int64_t> bytes, blocks, told;  // told: the bytes at the last report
};

std::atomic<bool> g_on{false};
CallStacks g_stacks;
Block* g_blocks = nullptr;  // kShards tables of kPlaces, linear probing
Sum* g_sums = nullptr;      // by stack number; 0: no stack
Shard g_shards[kShards];
std::atomic<uint8_t> g_large_at[size_t{1} << 16];  // how many large blocks hash here, up to 255 (then it stays)
std::atomic<int64_t> g_bytes{0}, g_count{0}, g_large{0};
std::atomic<uint64_t> g_missed{0};

uint64_t hash_of(const void* p) { return (reinterpret_cast<uintptr_t>(p) >> 4) * 0x9E3779B97F4A7C15ull; }
bool small_counts(uint64_t h) { return h >> 58 == 0; }
static_assert(kSmallPart == 64);
std::atomic<uint8_t>& large_at(uint64_t h) { return g_large_at[h >> 20 & 0xFFFF]; }

size_t shard_of(uint64_t h) { return h >> 40 & (kShards - 1); }
size_t place_of(uint64_t h) { return h >> 24 & (kPlaces - 1); }

void add(const Block& b, int sign) {
    const int64_t n = b.size >= kLargeBytes ? sign : sign * static_cast<int64_t>(kSmallPart);
    const int64_t bytes = n * static_cast<int64_t>(b.size);
    Sum& s = g_sums[b.stack];
    s.bytes.fetch_add(bytes, std::memory_order_relaxed);
    s.blocks.fetch_add(n, std::memory_order_relaxed);
    g_bytes.fetch_add(bytes, std::memory_order_relaxed);
    g_count.fetch_add(n, std::memory_order_relaxed);
    if (b.size >= kLargeBytes) g_large.fetch_add(sign, std::memory_order_relaxed);
}

}  // namespace

bool on() { return g_on.load(std::memory_order_relaxed); }

bool start() {
    if (on()) return true;
    const auto room = [](size_t bytes) {
        void* const m = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        return m == MAP_FAILED ? nullptr : m;
    };
    if (!g_stacks.start()) return false;
    if (!g_blocks) g_blocks = static_cast<Block*>(room(kShards * kPlaces * sizeof(Block)));
    if (!g_sums) g_sums = static_cast<Sum*>(room((CallStacks::kMost + 1) * sizeof(Sum)));
    if (!g_blocks || !g_sums) return false;
    g_on.store(true, std::memory_order_release);
    return true;
}

void made(const void* p, size_t size, const void* frame) {
    if (!p || !g_on.load(std::memory_order_acquire)) return;
    const uint64_t h = hash_of(p);
    const bool large = size >= kLargeBytes;
    if (!large && !small_counts(h)) return;
    const Block b{reinterpret_cast<uintptr_t>(p), static_cast<uint32_t>(std::min<size_t>(size, UINT32_MAX)),
                  g_stacks.id(frame, kFrames)};
    Shard& s = g_shards[shard_of(h)];
    Block* const t = g_blocks + shard_of(h) * kPlaces;
    pthread_mutex_lock(&s.mtx);
    if (s.used >= kPlaces / 8 * 7) {
        pthread_mutex_unlock(&s.mtx);
        g_missed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    size_t i = place_of(h);
    while (t[i].p != 0 && t[i].p != b.p) i = (i + 1) & (kPlaces - 1);
    const Block before = t[i];  // the same address: it was freed past this module
    if (before.p == 0) ++s.used;
    t[i] = b;
    pthread_mutex_unlock(&s.mtx);
    if (before.p != 0) add(before, -1);
    add(b, 1);
    if (large && !small_counts(h) && (before.p == 0 || before.size < kLargeBytes)) {
        std::atomic<uint8_t>& n = large_at(h);
        uint8_t have = n.load(std::memory_order_relaxed);
        while (have != 255 && !n.compare_exchange_weak(have, static_cast<uint8_t>(have + 1), std::memory_order_release,
                                                       std::memory_order_relaxed)) {
        }
    }
}

void gone(const void* p) {
    if (!p || !g_on.load(std::memory_order_acquire)) return;
    const uint64_t h = hash_of(p);
    if (!small_counts(h) && large_at(h).load(std::memory_order_acquire) == 0) return;
    Shard& s = g_shards[shard_of(h)];
    Block* const t = g_blocks + shard_of(h) * kPlaces;
    const auto key = reinterpret_cast<uintptr_t>(p);
    pthread_mutex_lock(&s.mtx);
    size_t i = place_of(h);
    while (t[i].p != 0 && t[i].p != key) i = (i + 1) & (kPlaces - 1);
    const Block b = t[i];
    if (b.p != 0) {
        // Those after it move up, so that a search never ends at a hole before its block.
        for (size_t j = i;;) {
            j = (j + 1) & (kPlaces - 1);
            if (t[j].p == 0) break;
            const size_t home = place_of(hash_of(reinterpret_cast<const void*>(t[j].p)));
            if (((j - home) & (kPlaces - 1)) < ((j - i) & (kPlaces - 1))) continue;
            t[i] = t[j];
            i = j;
        }
        t[i] = Block{};
        --s.used;
    }
    pthread_mutex_unlock(&s.mtx);
    if (b.p == 0) return;
    add(b, -1);
    if (b.size < kLargeBytes || small_counts(h)) return;
    std::atomic<uint8_t>& n = large_at(h);
    uint8_t have = n.load(std::memory_order_relaxed);
    while (have != 255 && have != 0 && !n.compare_exchange_weak(have, static_cast<uint8_t>(have - 1), std::memory_order_release,
                                                                std::memory_order_relaxed)) {
    }
}

Total total() {
    return {g_bytes.load(std::memory_order_relaxed), g_count.load(std::memory_order_relaxed), g_large.load(std::memory_order_relaxed),
            g_missed.load(std::memory_order_relaxed)};
}

size_t holders(Holder* out, size_t most) {
    if (!on() || !out || most == 0) return 0;
    size_t n = 0;
    for (size_t id = 0; id <= CallStacks::kMost; ++id) {
        Sum& s = g_sums[id];
        const int64_t bytes = s.bytes.load(std::memory_order_relaxed), told = s.told.load(std::memory_order_relaxed);
        if (bytes == 0 && told == 0) continue;
        s.told.store(bytes, std::memory_order_relaxed);
        if (bytes <= 0 || (n == most && bytes <= out[n - 1].bytes)) continue;
        Holder h{bytes, s.blocks.load(std::memory_order_relaxed), bytes - told, 0, {}};
        if (const CallStacks::Stack* const at = g_stacks.find(static_cast<uint32_t>(id))) {
            h.calls = std::min(at->n, kFrames);
            std::copy_n(at->pc, h.calls, h.pc);
        }
        size_t i = n < most ? n++ : n - 1;
        for (; i > 0 && out[i - 1].bytes < bytes; --i) out[i] = out[i - 1];
        out[i] = h;
    }
    return n;
}

}  // namespace machlator::core::heap_census
