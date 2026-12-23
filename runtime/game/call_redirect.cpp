#include "call_redirect.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <vector>

#include "../core/logger.hpp"
#include "../loader/macho_mapper.hpp"
#include "stub_pool.hpp"
#include "verified_patch.hpp"

namespace machlator::game {

#if defined(__aarch64__)
bool redirect_calls(const loader::LoadedImage& img, const CallRedirect* calls, size_t count, const char* group) {
    constexpr const char* kTag = "MLR_RUN";
    constexpr size_t kStubWords = 4;
    const auto page = static_cast<size_t>(getpagesize());
    if (count == 0 || count * kStubWords * 4 > page) return false;
    uint64_t lo = ~uint64_t{0}, hi = 0;
    for (size_t i = 0; i < count; ++i) {
        lo = std::min(lo, calls[i].at);
        hi = std::max(hi, calls[i].at);
        const uint32_t word = *reinterpret_cast<const uint32_t*>(calls[i].at);
        if ((word & 0xFC000000u) != 0x94000000u) {
            MLR_LOGE(kTag, "%s: %s is not a call (0x%08x); nothing changed", group, calls[i].name, word);
            return false;
        }
    }
    uint32_t* const stubs = map_stub_pool(static_cast<uintptr_t>(lo), static_cast<uintptr_t>(hi), page);
    if (!stubs) {
        MLR_LOGE(kTag, "%s: no free page within reach of the calls; nothing changed", group);
        return false;
    }
    std::vector<VerifiedInsnPatch> patches;
    patches.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        uint32_t* const stub = stubs + kStubWords * i;
        stub[0] = 0x58000050u;  // ldr x16, #8
        stub[1] = 0xD61F0200u;  // br x16
        std::memcpy(stub + 2, &calls[i].to, 8);
        const auto away = static_cast<int64_t>(reinterpret_cast<uint64_t>(stub) - calls[i].at);
        patches.push_back({calls[i].name, calls[i].at - static_cast<uint64_t>(img.base),
                           *reinterpret_cast<const uint32_t*>(calls[i].at),
                           0x94000000u | (static_cast<uint32_t>(away >> 2) & 0x03FFFFFFu)});
    }
    __builtin___clear_cache(reinterpret_cast<char*>(stubs), reinterpret_cast<char*>(stubs + kStubWords * count));
    if (mprotect(stubs, page, PROT_READ | PROT_EXEC) != 0) {
        MLR_LOGE(kTag, "%s: mprotect of the stubs failed (errno %d); nothing changed", group, errno);
        munmap(stubs, page);
        return false;
    }
    if (apply_patch_group(static_cast<uintptr_t>(img.base), patches.data(), patches.size(), group)) return true;
    munmap(stubs, page);
    return false;
}
#else
bool redirect_calls(const loader::LoadedImage&, const CallRedirect*, size_t, const char*) { return false; }
#endif

}  // namespace machlator::game
