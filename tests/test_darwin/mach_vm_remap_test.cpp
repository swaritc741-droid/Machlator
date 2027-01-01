// mach_vm_remap must not round a size near UINT64_MAX through zero and map one page with success. The runner
// extracts mach_vm_remap_impl and its two /proc/self/maps helpers unchanged from runtime/darwin/darwin_libsystem_ext.cpp
// and runs them on an Android device, where the same Linux interfaces the runtime uses are present.

#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace machlator {
enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };
void log_msg(LogLevel, const char*, const char*, ...) {}
}  // namespace machlator

#define MLR_LOGW(tag, ...) ::machlator::log_msg(::machlator::LogLevel::Warn, (tag), __VA_ARGS__)

namespace machlator::core {
using MemoryTwiceHook = bool (*)(void* src, size_t len, void* dst);
inline std::atomic<MemoryTwiceHook> g_memory_twice_hook{nullptr};
inline void before_unmap(void*, size_t) {}
}  // namespace machlator::core

namespace machlator::darwin {
constexpr int kKernSuccess = 0, kKernInvalidArgument = 4, kKernFailure = 5;
constexpr const char* kTag = "MLR_SYS";
std::string caller_text(const void*) { return {}; }

namespace cold {
class Change {
public:
    Change(const void*, size_t) {}
    void unmapped() {}
};
}  // namespace cold

namespace {
// @PRODUCTION_MACH_VM_REMAP@
}  // namespace
}  // namespace machlator::darwin

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

}  // namespace

int main() {
    using machlator::darwin::mach_vm_remap_impl;
    constexpr int kAnywhere = 0x1;
    const uint64_t pg = static_cast<uint64_t>(getpagesize());
    const size_t map_len = static_cast<size_t>(pg * 2);
    auto* base = static_cast<uint8_t*>(::mmap(nullptr, map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(base != MAP_FAILED, "the two-page source mapping is made");
    if (base == MAP_FAILED) {
        std::printf("mach_vm_remap test: %d checks, %d failed\n", g_checks, g_failed);
        return 1;
    }
    std::memset(base, 0x5a, map_len);

    // size UINT64_MAX with an unaligned source makes the unchecked rounding sum land on one page after wrapping.
    const uint64_t src = reinterpret_cast<uint64_t>(base) + pg / 4;
    constexpr uint64_t kSentinel = 0x5a5a5a5a5a5a5a5aULL;
    uint64_t target = kSentinel;
    int cur_prot = -1, max_prot = -1;
    const int huge_rc = mach_vm_remap_impl(0, &target, UINT64_MAX, 0, kAnywhere, 0, src, 1, &cur_prot, &max_prot, 0);
    char huge_what[192];
    std::snprintf(huge_what, sizeof(huge_what),
                  "mach_vm_remap size UINT64_MAX is an error (got rc %d, target %#llx)", huge_rc,
                  static_cast<unsigned long long>(target));
    check(huge_rc != 0, huge_what);
    check(target == kSentinel, "the failed remap leaves the target address untouched");

    // A small copy through the same production path still works: the overflow check must not refuse ordinary remaps.
    uint64_t small_target = 0;
    cur_prot = max_prot = -1;
    const int small_rc = mach_vm_remap_impl(0, &small_target, 100, 0, kAnywhere, 0, src, 1, &cur_prot, &max_prot, 0);
    char small_what[160];
    std::snprintf(small_what, sizeof(small_what), "a small copy remap still succeeds (got rc %d)", small_rc);
    check(small_rc == 0, small_what);
    if (small_rc == 0) {
        const uintptr_t dst_page = static_cast<uintptr_t>(small_target - (src & (pg - 1)));
        check(std::memcmp(reinterpret_cast<void*>(dst_page), base, static_cast<size_t>(pg)) == 0,
              "the small copy remap copies the source page");
        ::munmap(reinterpret_cast<void*>(dst_page), static_cast<size_t>(pg));
    }

    ::munmap(base, map_len);
    std::printf("mach_vm_remap test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
