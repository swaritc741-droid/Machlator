// A program's code that comes into memory at its first use (runtime/loader/lazy_code.hpp), on a PC: the bytes that
// come, how much memory the untouched part takes, threads that reach one chunk at the same moment, a write into such
// code, a call into it, what happens before a change of protection, and the cases that stay copies.

#include <sys/stat.h>
#include <sys/wait.h>

#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include <ucontext.h>

#include "loader/lazy_code.hpp"

namespace lc = machlator::loader::lazy_code;

namespace {

int g_failed = 0;
#define CHECK(cond, ...)                                    \
    do {                                                    \
        if (!(cond)) {                                      \
            ++g_failed;                                     \
            std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            std::printf(__VA_ARGS__);                       \
            std::printf("\n");                              \
        }                                                   \
    } while (0)

constexpr size_t kPage = 4096;
constexpr size_t kChunk = lc::kChunkLeast;
constexpr size_t kLen = 8u << 20;
constexpr uint64_t kFileOff = 12345;  // code does not begin at a page of its file

std::atomic<uint64_t> g_faults{0}, g_refused{0};

uint8_t byte_at(size_t i) { return static_cast<uint8_t>((i * 2654435761u) >> 13 ^ (i >> 3)); }

bool was_write(void* uctx) {
    auto* uc = static_cast<ucontext_t*>(uctx);
#if defined(__x86_64__)
    return (uc->uc_mcontext.gregs[REG_ERR] & 2) != 0;
#else
    (void)uc;
    return false;
#endif
}

// As the runtime's crash handler does. What the code does not allow is counted, and the page is then opened for the
// write, so that the test goes on (the runtime reports a crash there).
void on_segv(int, siginfo_t* info, void* uctx) {
    g_faults.fetch_add(1, std::memory_order_relaxed);
    if (lc::on_fault(info->si_addr, was_write(uctx))) return;
    g_refused.fetch_add(1, std::memory_order_relaxed);
    const auto page = reinterpret_cast<uintptr_t>(info->si_addr) & ~(kPage - 1);
    if (mprotect(reinterpret_cast<void*>(page), kPage, PROT_READ | PROT_WRITE) != 0) _exit(70);
}

// Resident kilobytes of the mappings named `what`, from /proc/self/smaps.
long resident_kb(const char* what) {
    FILE* f = std::fopen("/proc/self/smaps", "re");
    if (!f) return -1;
    char line[512];
    bool mine = false;
    long kb = 0, total = 0;
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long a, b;
        if (std::sscanf(line, "%lx-%lx ", &a, &b) == 2 && std::strchr(line, '-') < std::strchr(line, ' ')) {
            mine = std::strstr(line, what) != nullptr;
        } else if (mine && std::sscanf(line, "Rss: %ld kB", &kb) == 1) {
            total += kb;
        }
    }
    std::fclose(f);
    return total;
}

void* reserve(size_t len) {
    // Twice the size, so that a start on a chunk's border can be cut out of it.
    auto* raw = static_cast<uint8_t*>(mmap(nullptr, len + kChunk, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (raw == MAP_FAILED) return nullptr;
    return reinterpret_cast<void*>((reinterpret_cast<uintptr_t>(raw) + kChunk - 1) & ~(kChunk - 1));
}

}  // namespace

int main() {
    setenv("MACHLATOR_LAZY_CODE", "1", 1);
    CHECK(lc::wanted(), "the switch is read");

    // The program's file: a known byte at every place, a function at the start of chunk 5.
    char path[] = "/tmp/mlr_lazy_code_XXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0, "temp file");
    std::vector<uint8_t> bytes(kFileOff + kLen);
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = byte_at(i);
#if defined(__x86_64__)
    const uint8_t fn[] = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3};  // mov eax, 42; ret
#elif defined(__aarch64__)
    const uint8_t fn[] = {0x40, 0x05, 0x80, 0x52, 0xC0, 0x03, 0x5F, 0xD6};  // mov w0, #42; ret
#else
    const uint8_t fn[] = {0};
#endif
    std::memcpy(&bytes[kFileOff + 5 * kChunk], fn, sizeof(fn));
    CHECK(write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()), "write the file");
    const uint8_t* want = bytes.data() + kFileOff;

    struct sigaction sa {};
    sa.sa_sigaction = &on_segv;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);

    // What stays a copy: a short stretch, one not on chunks, no file.
    {
        auto* small = static_cast<uint8_t*>(reserve(lc::kLeastBytes));
        CHECK(lc::add(reinterpret_cast<uintptr_t>(small), lc::kLeastBytes - kChunk, fd, 0, kPage) == lc::Added::kCopy, "a short stretch is copied");
        CHECK(lc::add(reinterpret_cast<uintptr_t>(small) + kPage, lc::kLeastBytes, fd, 0, kPage) == lc::Added::kCopy, "off a chunk's border");
        CHECK(lc::add(reinterpret_cast<uintptr_t>(small), lc::kLeastBytes, -1, 0, kPage) == lc::Added::kCopy, "no file");
        small[0] = 7;  // still ordinary memory
        CHECK(small[0] == 7 && lc::stats().images == 0, "nothing was changed");
    }

    auto* code = static_cast<uint8_t*>(reserve(kLen));
    CHECK(code != nullptr, "address space");
    const lc::Added added = lc::add(reinterpret_cast<uintptr_t>(code), kLen, fd, kFileOff, kPage);
    if (added != lc::Added::kLazy) {
        // A kernel that lets nobody run code from such memory: the loader copies, and that is all there is to test.
        std::printf("lazy_code: this kernel gave no such memory (errno %d): only the fallback was tested\n", errno);
        unlink(path);
        return g_failed ? 1 : 0;
    }
    close(fd);  // the region keeps a descriptor of its own

    // Nothing of it is in memory.
    lc::Stats st = lc::stats();
    CHECK(st.images == 1 && st.bytes == kLen && st.present_bytes == 0 && st.loads == 0, "nothing read yet");
    CHECK(resident_kb("memfd:mlr-code") == 0, "no memory yet: %ld kB", resident_kb("memfd:mlr-code"));

    // One byte: its chunk comes, with the file's bytes, and no other.
    const size_t probe = 3 * kChunk + 777;
    CHECK(code[probe] == want[probe], "the byte read is the file's");
    CHECK(g_faults.load() == 1 && g_refused.load() == 0, "one fault: %llu", static_cast<unsigned long long>(g_faults.load()));
    CHECK(std::memcmp(code + 3 * kChunk, want + 3 * kChunk, kChunk) == 0, "the whole chunk is the file's");
    CHECK(g_faults.load() == 1, "no second fault in a chunk that is there");
    st = lc::stats();
    CHECK(st.present_bytes == kChunk && st.loads == 1 && st.failed == 0, "one chunk there");
    const long kb = resident_kb("memfd:mlr-code");
    CHECK(kb > 0 && kb <= static_cast<long>(kChunk / 1024), "memory for one chunk at most: %ld kB", kb);

    // A call into such code.
    if (sizeof(fn) > 1) {
        const auto call = reinterpret_cast<int (*)()>(code + 5 * kChunk);
        const uint64_t before = g_faults.load();
        CHECK(call() == 42, "the function runs");
        CHECK(g_faults.load() == before + 1 && call() == 42 && g_faults.load() == before + 1, "one fault for it");
    }

    // A write into a chunk that is there, and into one that is not: refused (a crash in the runtime), the chunk whole.
    {
        const uint64_t refused = g_refused.load();
        volatile uint8_t* p = code + 3 * kChunk + 10;
        *p = 0x55;
        CHECK(g_refused.load() == refused + 1, "a write into code is not the code's to allow");
        volatile uint8_t* q = code + 9 * kChunk + 10;
        *q = 0x66;
        CHECK(g_refused.load() == refused + 2, "nor into code that was not read yet");
        CHECK(std::memcmp(code + 9 * kChunk + 16, want + 9 * kChunk + 16, kChunk - 16) == 0, "and that chunk came first");
        CHECK(*q == 0x66, "the test's own write");
    }

    // Before a change of protection: every chunk of the range is there, without a fault, errno untouched.
    {
        const uint64_t faults = g_faults.load();
        errno = 1234;
        lc::make_present(code + 20 * kChunk + 5, 3 * kChunk);  // touches chunks 20 .. 23
        CHECK(errno == 1234, "errno is the caller's");
        CHECK(g_faults.load() == faults, "no fault for it");
        CHECK(mprotect(code + 20 * kChunk, 4 * kChunk, PROT_READ | PROT_WRITE) == 0, "writable");
        CHECK(std::memcmp(code + 20 * kChunk, want + 20 * kChunk, 4 * kChunk) == 0, "the file's bytes, not zeros");
        CHECK(g_faults.load() == faults, "still none");
        lc::make_present(nullptr, 0);
        lc::make_present(&st, sizeof(st));  // other memory: nothing
    }

    // What a first use costs on this PC, one thread, the file in the kernel's cache: a figure for the log, not a check.
    {
        const int64_t t0 = lc::now_ns();
        unsigned sum = 0;
        for (size_t c = 100; c < 200; ++c) sum += code[c * kChunk + 64];
        const int64_t t1 = lc::now_ns();
        std::printf("lazy_code: 100 chunks at their first use, one after the other: %.1f us each (fault, read, protect)%s\n",
                    static_cast<double>(t1 - t0) / 100e3, sum ? "" : " ");
    }

    // Many threads through all of it at once: every chunk is read exactly once, and everybody sees the file's bytes.
    {
        const size_t chunks = kLen / kChunk;
        std::atomic<uint64_t> wrong{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t] {
                for (size_t k = 0; k < chunks; ++k) {
                    const size_t c = (k * 37 + static_cast<size_t>(t) * 101) % chunks;
                    if (c == 3 || c == 9 || (c >= 20 && c <= 23)) continue;  // written above
                    const size_t at = c * kChunk + (k * 131 + static_cast<size_t>(t)) % kChunk;
                    if (code[at] != want[at]) wrong.fetch_add(1, std::memory_order_relaxed);
                    if (std::memcmp(code + c * kChunk, want + c * kChunk, kChunk) != 0) wrong.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (auto& th : threads) th.join();
        CHECK(wrong.load() == 0, "%llu reads saw other bytes than the file's", static_cast<unsigned long long>(wrong.load()));
        st = lc::stats();
        CHECK(st.loads == chunks && st.present_bytes == kLen && st.failed == 0, "every chunk once: %llu of %zu",
              static_cast<unsigned long long>(st.loads), chunks);
    }

    // A file that ends inside the code is not taken at all: the range stays ordinary memory for the loader's copy.
    // One that is cut short while the game runs: the chunk cannot be read, the access is not run again.
    {
        char path2[] = "/tmp/mlr_lazy_code_XXXXXX";
        const int fd2 = mkstemp(path2);
        std::vector<uint8_t> half(kLen / 2, 0x11);
        CHECK(write(fd2, half.data(), half.size()) == static_cast<ssize_t>(half.size()), "write the short file");
        auto* code2 = static_cast<uint8_t*>(reserve(kLen));
        CHECK(lc::add(reinterpret_cast<uintptr_t>(code2), kLen, fd2, 0, kPage) == lc::Added::kCopy, "a file too short is refused");
        code2[kLen - 1] = 9;
        CHECK(code2[kLen - 1] == 9 && lc::stats().images == 1, "and its range is still ordinary memory");
        CHECK(write(fd2, half.data(), half.size()) == static_cast<ssize_t>(half.size()), "the file's other half");
        CHECK(lc::add(reinterpret_cast<uintptr_t>(code2), kLen, fd2, 0, kPage) == lc::Added::kLazy, "second image");
        CHECK(code2[100] == 0x11, "its first half reads");
        CHECK(ftruncate(fd2, static_cast<off_t>(kLen / 2)) == 0, "the file is cut short");
        CHECK(!lc::failed_at(code2 + kLen - 1), "not failed before anybody asked");
        CHECK(!lc::on_fault(code2 + kLen - 1, false), "past the file's end: no");
        CHECK(lc::failed_at(code2 + kLen - 1) && !lc::failed_at(code2 + 100) && !lc::failed_at(&fd2), "the crash report can say why");
        CHECK(lc::stats().failed == 1 && lc::stats().images == 2, "counted");
        // The image goes (a library that failed to load).
        lc::remove(reinterpret_cast<uintptr_t>(code2), kLen);
        CHECK(lc::stats().images == 1 && lc::find(reinterpret_cast<uintptr_t>(code2)) == nullptr, "removed");
        CHECK(!lc::on_fault(code2 + 5, false), "no such code any more");
        munmap(code2, kLen);
        close(fd2);
        unlink(path2);
    }

    unlink(path);
    if (g_failed) {
        std::printf("lazy_code: %d check(s) FAILED\n", g_failed);
        return 1;
    }
    std::printf("lazy_code: passed (%llu faults, %llu chunks read, the longest %.0f us)\n",
                static_cast<unsigned long long>(g_faults.load()), static_cast<unsigned long long>(lc::stats().loads),
                static_cast<double>(lc::stats().longest_ns) / 1e3);
    return 0;
}
