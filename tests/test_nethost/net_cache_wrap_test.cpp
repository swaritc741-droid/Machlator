// a read range whose off + len wraps in uint64_t is clamped to the file's end. The real
// runtime/vfs/net_cache.cpp is linked below; no network is made: every block asked about here is already present,
// or only queued by prefetch. The hits, stamps and prefetch queue show which blocks the production range loop saw.

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <memory>

#define private public
#include "../../runtime/vfs/net_cache.hpp"
#undef private
#include "../../runtime/core/logger.hpp"

namespace machlator {
LogLevel min_log_level() { return LogLevel::Error; }
void log_msg(LogLevel, const char*, const char*, ...) {}
bool log_first_time(const char*) { return true; }
}  // namespace machlator

namespace {

using machlator::vfs::NetCache;
using machlator::vfs::NetCacheConfig;
using machlator::vfs::kBlock;

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

struct FileBlocks {
    NetCache::File f;
    FileBlocks(uint64_t size, uint8_t state) {
        f.rel = "wrap.bin";
        f.size = size;
        f.nblocks = static_cast<uint32_t>((size + kBlock - 1) / kBlock);
        f.state = std::make_unique<std::atomic<uint8_t>[]>(f.nblocks);
        f.stamp = std::make_unique<std::atomic<uint32_t>[]>(f.nblocks);
        for (uint32_t b = 0; b < f.nblocks; ++b) {
            f.state[b].store(state);
            f.stamp[b].store(0);
        }
    }
};

}  // namespace

int main() {
    NetCacheConfig cfg;
    cfg.game_dir = "/tmp/mlr-wrap-no-network";
    cfg.limit = 1ull << 30;
    NetCache cache(cfg);

    constexpr uint64_t off = kBlock;
    // off + len == 1 (mod 2^64). Clamped, the range is [1 MiB, 3 MiB): blocks 1 and 2.
    constexpr uint64_t len = UINT64_MAX - off + 2;

    {
        FileBlocks present(3 * kBlock, 2);
        const uint64_t hits0 = cache.hits_.load();
        check(cache.ensure(&present.f, off, len, false), "ensure of a wrapped range with present blocks succeeds");
        check(cache.hits_.load() - hits0 == 2, "ensure reaches both blocks through the file's end");
        check(present.f.stamp[1].load() != 0 && present.f.stamp[2].load() != 0,
              "ensure stamps the clamped last block");
    }
    {
        FileBlocks present(3 * kBlock, 2);
        const uint64_t hits0 = cache.hits_.load();
        uint8_t byte = 0;
        const ssize_t got = cache.read_guarded(&present.f, -1, &byte, static_cast<size_t>(len), static_cast<int64_t>(off), true);
        check(got == -1, "read_guarded reaches the read call (an invalid fd here)");
        check(cache.hits_.load() - hits0 == 1, "read_guarded takes its present-block fast path once");
        check(present.f.stamp[1].load() != 0 && present.f.stamp[2].load() != 0,
              "read_guarded stamps the clamped last block");
    }
    {
        FileBlocks absent(3 * kBlock, 0);
        cache.prefetch(&absent.f, off, len);
        size_t blocks = 0;
        bool first = false, second = false;
        for (const auto& [file, block] : cache.pf_queue_) {
            if (file != &absent.f) continue;
            ++blocks;
            first = first || block == 1;
            second = second || block == 2;
        }
        check(blocks == 2 && first && second, "prefetch queues exactly blocks 1 and 2 for the clamped range");
    }

    std::printf("net cache wrap: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
