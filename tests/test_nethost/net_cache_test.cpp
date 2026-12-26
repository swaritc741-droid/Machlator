// The phone's cache of a PC's game (runtime/vfs/net_cache.cpp) against the real Machlator Host: every byte the game reads is
// the PC's while blocks are given back under it, a file larger than the limit stays inside it, and files that are all there
// keep no descriptor. Built and run by run_net_cache_test.py.
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// The limits a player can choose start at 1 GiB; the test sets a smaller one.
#define private public
#include "../../runtime/vfs/net_cache.hpp"
#undef private
#include "../../runtime/core/logger.hpp"

namespace machlator {
void log_msg(LogLevel level, const char* tag, const char* fmt, ...) {
    if (level < LogLevel::Warn) return;
    char text[600];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    std::printf("  [%s] %s\n", tag, text);
}
bool log_first_time(const char*) { return false; }
}  // namespace machlator

using namespace machlator::vfs;

namespace {

std::atomic<int> g_bad{0};
void check(bool ok, const char* what) {
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_bad;
}

constexpr uint64_t kMiB = 1ull << 20;
constexpr int kLarge = 6, kSmall = 300;
struct Spec {
    std::string rel;
    uint64_t size;
    uint64_t seed;
};
std::vector<Spec> specs() {
    std::vector<Spec> all;
    all.push_back({"data/huge.pak", 60 * kMiB + 4321, 1});  // larger than the cache may be
    for (int i = 0; i < kLarge; ++i) {
        const auto n = static_cast<uint64_t>(i);
        all.push_back({"data/large" + std::to_string(i) + ".pak", (3 + n) * kMiB + 8 * n + 3, 10 + n});
    }
    for (int i = 0; i < kSmall; ++i) {
        const auto n = static_cast<uint64_t>(i);
        all.push_back({"small/f" + std::to_string(i), 1000 + 8 * n, 100 + n});
    }
    return all;
}

uint64_t word_at(uint64_t seed, uint64_t i) {
    const uint64_t v = (i + 1) * 0x9E3779B97F4A7C15ull ^ seed * 0xD6E8FEB86659FD93ull;
    return v ^ v >> 29;
}
bool right(const uint8_t* p, uint64_t n, uint64_t off, uint64_t seed) {
    for (uint64_t i = 0; i < n;) {
        const uint64_t at = off + i, w = word_at(seed, at / 8);
        const uint64_t part = std::min<uint64_t>(8 - at % 8, n - i);
        if (std::memcmp(p + i, reinterpret_cast<const uint8_t*>(&w) + at % 8, part) != 0) return false;
        i += part;
    }
    return true;
}

int make_files(const std::string& root) {
    for (const Spec& s : specs()) {
        std::vector<uint64_t> words(s.size / 8 + 1);
        for (size_t i = 0; i < words.size(); ++i) words[i] = word_at(s.seed, i);
        FILE* f = std::fopen((root + "/" + s.rel).c_str(), "wb");
        if (!f || std::fwrite(words.data(), 1, s.size, f) != s.size || std::fclose(f) != 0) return 1;
    }
    return 0;
}

struct Game {
    NetCache& cache;
    Spec spec;
    NetCache::File* f;
    int fd;
    Game(NetCache& c, const Spec& s) : cache(c), spec(s), f(c.find(s.rel)) {
        fd = ::open((c.tree_dir() + "/" + s.rel).c_str(), O_RDONLY | O_CLOEXEC);
    }
    Game(const Game&) = delete;
    ~Game() { ::close(fd); }
    bool read(uint64_t off, uint64_t n) {
        std::vector<uint8_t> buf(n);
        const ssize_t got = cache.read_guarded(f, fd, buf.data(), n, static_cast<int64_t>(off), true);
        const uint64_t want = off >= spec.size ? 0 : std::min(n, spec.size - off);
        return got >= 0 && static_cast<uint64_t>(got) == want && right(buf.data(), want, off, spec.seed);
    }
};

// Bytes the mirror really takes.
uint64_t on_disk(NetCache& c) {
    uint64_t n = 0;
    for (const Spec& s : specs()) {
        struct stat st {};
        if (::stat((c.tree_dir() + "/" + s.rel).c_str(), &st) == 0) n += static_cast<uint64_t>(st.st_blocks) * 512;
    }
    return n;
}
int open_mirror_files(NetCache& c) {
    int n = 0;
    DIR* d = ::opendir("/proc/self/fd");
    while (dirent* e = ::readdir(d)) {
        char to[4096];
        const ssize_t len = ::readlinkat(::dirfd(d), e->d_name, to, sizeof(to) - 1);
        if (len > 0) n += std::string(to, static_cast<size_t>(len)).rfind(c.tree_dir() + "/", 0) == 0;
    }
    ::closedir(d);
    return n;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 4096);
    if (argc == 3 && std::string(argv[1]) == "make") return make_files(argv[2]);
    if (argc != 7) return 2;
    NetCacheConfig cfg;
    cfg.host.addr = "127.0.0.1";
    cfg.host.port = static_cast<uint16_t>(std::atoi(argv[1]));
    cfg.host.client_id = argv[2];
    for (const char* p = argv[3]; p[0] && p[1]; p += 2) {
        cfg.host.key.push_back(static_cast<uint8_t>(std::strtoul(std::string(p, 2).c_str(), nullptr, 16)));
    }
    cfg.root_name = argv[4];
    cfg.game_dir = argv[5];
    const int seconds = std::atoi(argv[6]);
    const std::vector<Spec> all = specs();
    constexpr uint64_t kLimit = 24 * kMiB;
    std::string err;
    {
        NetCache cache(cfg);
        if (!cache.open(err)) {
            std::printf("FAIL open: %s\n", err.c_str());
            return 1;
        }
        cache.limit_ = kLimit;
        check(cache.file_count() == all.size(), "every file of the PC is in the mirror");

        {
            Game g(cache, all[0]);
            bool good = true;
            uint64_t most = 0, most_disk = 0;
            for (uint64_t off = 0; off < g.spec.size; off += 700001) {
                good = g.read(off, 700001) && good;
                most = std::max(most, cache.used_.load());
                most_disk = std::max(most_disk, on_disk(cache));
            }
            check(good, "a file larger than the limit, read from start to end: every byte is the PC's");
            std::printf("       at most %.1f MiB used, %.1f MiB on the disk, the limit is %.1f MiB\n",
                        static_cast<double>(most) / 1048576.0, static_cast<double>(most_disk) / 1048576.0,
                        static_cast<double>(kLimit) / 1048576.0);
            check(most <= kLimit && most_disk <= kLimit + kMiB, "it stays inside the limit");
        }
        {
            bool good = true;
            for (int i = 0; i < kSmall; ++i) good = Game(cache, all[static_cast<size_t>(1 + kLarge + i)]).read(0, 4096) && good;
            check(good, "small files: every byte is the PC's");
            const int left = open_mirror_files(cache);
            std::printf("       %d files read, %d descriptors of the mirror still open\n", kSmall, left);
            check(left <= 8, "files that are all there keep no descriptor");
        }

        cache.start_prefetcher();
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> reads{0}, wrong{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t] {
                uint64_t s = 77u + static_cast<uint64_t>(t);
                auto rnd = [&s](uint64_t n) {
                    s = s * 6364136223846793005ull + 1442695040888963407ull;
                    return (s >> 33) % n;
                };
                while (!stop) {
                    const Spec& spec = all[rnd(3) ? rnd(1 + kLarge) : rnd(all.size())];
                    Game g(cache, spec);
                    uint64_t off = rnd(spec.size);
                    for (int i = 0; i < 6 && !stop; ++i) {
                        const uint64_t n = 1 + rnd(rnd(4) ? 200000 : 3 * kMiB);
                        if (rnd(3) == 0) cache.prefetch(g.f, off + n, 4 * kMiB);
                        if (!g.read(off, n)) ++wrong;
                        ++reads;
                        off = rnd(2) ? off + n : rnd(spec.size);
                    }
                }
            });
        }
        // A file mapped while the others read, as before_mmap does it: from then on none of its blocks may go.
        std::this_thread::sleep_for(std::chrono::milliseconds(seconds * 300));
        const Spec& m = all[2];
        bool mapped_good = cache.ensure(cache.find(m.rel), 0, m.size, true);
        const int mfd = ::open((cache.tree_dir() + "/" + m.rel).c_str(), O_RDONLY | O_CLOEXEC);
        void* p = ::mmap(nullptr, m.size, PROT_READ, MAP_SHARED, mfd, 0);
        for (int i = 0; i < seconds * 7; ++i) {
            mapped_good = right(static_cast<const uint8_t*>(p), m.size, 0, m.seed) && mapped_good;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        stop = true;
        for (auto& t : threads) t.join();
        ::munmap(p, m.size);
        ::close(mfd);
        NetCacheStats st;
        cache.get_stats(st);
        std::printf("       %llu reads on 8 threads, %llu blocks fetched, %.0f MiB given back\n",
                    static_cast<unsigned long long>(reads.load()),
                    static_cast<unsigned long long>(st.blocks_missed + st.blocks_prefetched),
                    static_cast<double>(cache.evicted_bytes_.load()) / 1048576.0);
        check(wrong == 0, "reads while blocks are given back: every byte is the PC's");
        check(mapped_good, "a mapped file keeps all its blocks");
        check(cache.evicted_bytes_ > 100 * kMiB, "blocks were given back meanwhile");
        check(st.errors == 0, "no block was refused");
    }
    {
        cfg.evict = false;
        NetCache cache(cfg);
        if (!cache.open(err)) {
            std::printf("FAIL second open: %s\n", err.c_str());
            return 1;
        }
        size_t held = 0;
        bool good = true, times = true;
        for (const Spec& s : all) {
            Game g(cache, s);
            struct stat st {};
            times = ::fstat(g.fd, &st) == 0 && st.st_mtim.tv_sec * 1000000000ll + st.st_mtim.tv_nsec == g.f->mtime_ns && times;
            for (uint32_t b = 0; b < g.f->nblocks; ++b) {
                if (g.f->state[b] != 2) continue;
                ++held;
                std::vector<uint8_t> buf(kBlock);
                const uint64_t off = b * kBlock;
                const ssize_t n = ::pread(g.fd, buf.data(), kBlock, static_cast<off_t>(off));
                good = n == static_cast<ssize_t>(std::min(kBlock, s.size - off)) &&
                       right(buf.data(), static_cast<uint64_t>(n), off, s.seed) && good;
            }
        }
        std::printf("       %zu blocks held at the next start\n", held);
        check(held > 0 && good, "the next start: every block the index lists is the PC's");
        check(times, "file times are the PC's");
    }
    if (g_bad) std::printf("%d FAILED\n", g_bad.load());
    else std::printf("net cache: all checks passed\n");
    return g_bad ? 1 : 0;
}
