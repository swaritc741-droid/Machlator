#include "uncached_atomics.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <vector>

#ifdef __ANDROID__
#include <sys/prctl.h>
#endif

#include "../core/logger.hpp"
#include "../core/uncached_memory.hpp"
#include "../loader/dyld_compat.hpp"
#include "../loader/lazy_code.hpp"
#include "atomic_stubs.hpp"
#include "data_in_code.hpp"
#include "stub_pool.hpp"

#if defined(__aarch64__)

namespace uncached = machlator::core::uncached;

// The frame mlr_atomic_slow makes: x0 - x30, nzcv, fpcr, fpsr, q0 - q31. Above it lies the stub's own (atomic_stubs.hpp),
// with what x16, x17 and x30 held. The saved x30 is the address the stub goes on at.
extern "C" __attribute__((used, visibility("hidden"))) void mlr_atomic_slow_run(uint64_t* frame) {
    constexpr size_t kFrameWords = 0x310 / 8;
    uncached::Registers r;
    for (unsigned n = 0; n < 30; ++n) r.x[n] = frame + n;
    r.x[16] = frame + kFrameWords;
    r.x[17] = frame + kFrameWords + 1;
    r.x[30] = frame + kFrameWords + 2;
    constexpr size_t kBack = machlator::game::atomics::kReturnWord - machlator::game::atomics::kInstructionWord;
    uncached::run(*(reinterpret_cast<const uint32_t*>(frame[30]) - kBack), r);
}

// Called from a stub with blr; returns with ret. Every register and the flags come back out of the frame.
__asm__(R"(
    .text
    .p2align 2
    .globl mlr_atomic_slow
    .hidden mlr_atomic_slow
    .type mlr_atomic_slow, %function
mlr_atomic_slow:
    sub sp, sp, #0x310
    stp x0, x1, [sp, #0x00]
    stp x2, x3, [sp, #0x10]
    stp x4, x5, [sp, #0x20]
    stp x6, x7, [sp, #0x30]
    stp x8, x9, [sp, #0x40]
    stp x10, x11, [sp, #0x50]
    stp x12, x13, [sp, #0x60]
    stp x14, x15, [sp, #0x70]
    stp x16, x17, [sp, #0x80]
    stp x18, x19, [sp, #0x90]
    stp x20, x21, [sp, #0xa0]
    stp x22, x23, [sp, #0xb0]
    stp x24, x25, [sp, #0xc0]
    stp x26, x27, [sp, #0xd0]
    stp x28, x29, [sp, #0xe0]
    mrs x0, nzcv
    mrs x1, fpcr
    mrs x2, fpsr
    stp x30, x0, [sp, #0xf0]
    stp x1, x2, [sp, #0x100]
    stp q0, q1, [sp, #0x110]
    stp q2, q3, [sp, #0x130]
    stp q4, q5, [sp, #0x150]
    stp q6, q7, [sp, #0x170]
    stp q8, q9, [sp, #0x190]
    stp q10, q11, [sp, #0x1b0]
    stp q12, q13, [sp, #0x1d0]
    stp q14, q15, [sp, #0x1f0]
    stp q16, q17, [sp, #0x210]
    stp q18, q19, [sp, #0x230]
    stp q20, q21, [sp, #0x250]
    stp q22, q23, [sp, #0x270]
    stp q24, q25, [sp, #0x290]
    stp q26, q27, [sp, #0x2b0]
    stp q28, q29, [sp, #0x2d0]
    stp q30, q31, [sp, #0x2f0]
    mov x0, sp
    bl mlr_atomic_slow_run
    ldp q0, q1, [sp, #0x110]
    ldp q2, q3, [sp, #0x130]
    ldp q4, q5, [sp, #0x150]
    ldp q6, q7, [sp, #0x170]
    ldp q8, q9, [sp, #0x190]
    ldp q10, q11, [sp, #0x1b0]
    ldp q12, q13, [sp, #0x1d0]
    ldp q14, q15, [sp, #0x1f0]
    ldp q16, q17, [sp, #0x210]
    ldp q18, q19, [sp, #0x230]
    ldp q20, q21, [sp, #0x250]
    ldp q22, q23, [sp, #0x270]
    ldp q24, q25, [sp, #0x290]
    ldp q26, q27, [sp, #0x2b0]
    ldp q28, q29, [sp, #0x2d0]
    ldp q30, q31, [sp, #0x2f0]
    ldp x1, x2, [sp, #0x100]
    msr fpcr, x1
    msr fpsr, x2
    ldp x30, x0, [sp, #0xf0]
    msr nzcv, x0
    ldp x28, x29, [sp, #0xe0]
    ldp x26, x27, [sp, #0xd0]
    ldp x24, x25, [sp, #0xc0]
    ldp x22, x23, [sp, #0xb0]
    ldp x20, x21, [sp, #0xa0]
    ldp x18, x19, [sp, #0x90]
    ldp x16, x17, [sp, #0x80]
    ldp x14, x15, [sp, #0x70]
    ldp x12, x13, [sp, #0x60]
    ldp x10, x11, [sp, #0x50]
    ldp x8, x9, [sp, #0x40]
    ldp x6, x7, [sp, #0x30]
    ldp x4, x5, [sp, #0x20]
    ldp x2, x3, [sp, #0x10]
    ldp x0, x1, [sp, #0x00]
    add sp, sp, #0x310
    ret
    .size mlr_atomic_slow, .-mlr_atomic_slow
)");
extern "C" void mlr_atomic_slow();

#endif  // __aarch64__

namespace machlator::game {

#if defined(__aarch64__)
namespace {

constexpr const char* kTag = "MLR_RUN";

struct Site {
    uint32_t* at;
    uint32_t stub_word;  // the branch to its stub; 0: no pool in reach
};

// Stubs for sites[first, first + count), in one pool or, where no gap in reach takes it, in two for the halves. The bytes
// mapped.
size_t make_stubs(std::vector<Site>& sites, size_t first, size_t count) {
    const auto page = static_cast<size_t>(getpagesize());
    const size_t bytes = (atomics::pool_words(count) * 4 + page - 1) & ~(page - 1);
    const auto lo = reinterpret_cast<uintptr_t>(sites[first].at), hi = reinterpret_cast<uintptr_t>(sites[first + count - 1].at);
    uint32_t* const pool = map_stub_pool(lo, hi, bytes);
    if (!pool) {
        // Each try reads the process's whole list of mappings: a handful of sites is not worth more of them.
        if (count <= 64) return 0;
        return make_stubs(sites, first, count / 2) + make_stubs(sites, first + count / 2, count - count / 2);
    }
    const auto head = reinterpret_cast<uintptr_t>(pool);
    atomics::write_pool_head(pool, reinterpret_cast<uint64_t>(uncached::g_regions.load()), reinterpret_cast<uint64_t>(&mlr_atomic_slow));
    uint32_t* w = pool + atomics::kPoolHeadWords;
    for (size_t i = first; i < first + count; ++i, w += atomics::kStubWords) {
        atomics::write_stub(w, reinterpret_cast<uintptr_t>(w), head, reinterpret_cast<uintptr_t>(sites[i].at), *sites[i].at);
    }
    __builtin___clear_cache(reinterpret_cast<char*>(pool), reinterpret_cast<char*>(w));
    if (mprotect(pool, bytes, PROT_READ | PROT_EXEC) != 0) {
        MLR_LOGE(kTag, "Atomics: making their stubs executable failed (errno %d)", errno);
        munmap(pool, bytes);
        return 0;
    }
#if defined(PR_SET_VMA) && defined(PR_SET_VMA_ANON_NAME)
    prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, reinterpret_cast<uintptr_t>(pool), bytes, reinterpret_cast<uintptr_t>("machlator atomic stubs"));
#endif
    w = pool + atomics::kPoolHeadWords;
    for (size_t i = first; i < first + count; ++i, w += atomics::kStubWords) {
        sites[i].stub_word = atomics::branch_word(reinterpret_cast<uintptr_t>(sites[i].at), reinterpret_cast<uintptr_t>(w));
    }
    return bytes;
}

}  // namespace
#endif

void guard_uncached_atomics(loader::LoadedImage* img) {
#if defined(__aarch64__)
    if (!uncached::on()) return;
    const DataInCode data(img);
    const auto page = static_cast<uintptr_t>(getpagesize());
    size_t guarded = 0, left = 0, exclusive = 0, constants = 0, bytes = 0;
    std::vector<Site> sites;
    for (const auto& seg : img->parsed.segments) {
        if (seg.initprot != (PROT_READ | PROT_EXEC)) continue;  // Mach-O r-x: the same bits
        for (const auto& sec : seg.sections) {
            if ((sec.flags & 0x80000400u) == 0 || sec.size < 4) continue;  // S_ATTR_(PURE|SOME)_INSTRUCTIONS
            auto* host = static_cast<uint32_t*>(img->vm_to_host(sec.addr));
            if (!host) continue;
            const size_t n = static_cast<size_t>(sec.size / 4);
            sites.clear();
            for (size_t i = 0; i < n; ++i) {
                // LDXR and its family: size 001000 0 1 0 11111 o0 11111 Rn Rt. Nothing but the next STXR may stand behind
                // one, so they stay.
                if ((host[i] & 0x3FFF7C00u) == 0x085F7C00u && !data.covers(host + i)) ++exclusive;
                uncached::Instruction ins;
                // The stack (rn 31) is ordinary memory.
                if (!uncached::decode(host[i], ins) || ins.rn == 31 || data.covers(host + i)) continue;
                if (!atomics::among_code(host, n, i, [&](size_t j) { return data.covers(host + j); })) {
                    ++constants;
                    continue;
                }
                sites.push_back({host + i, 0});
            }
            if (sites.empty()) continue;
            for (size_t i = 0; i < sites.size(); i += atomics::kMaxStubs) {
                bytes += make_stubs(sites, i, std::min(atomics::kMaxStubs, sites.size() - i));
            }
            const uintptr_t lo = reinterpret_cast<uintptr_t>(host) & ~(page - 1);
            const uintptr_t hi = (reinterpret_cast<uintptr_t>(host + n) + page - 1) & ~(page - 1);
            auto* const range = reinterpret_cast<void*>(lo);
            loader::lazy_code::make_present(range, hi - lo);
            const bool writable = mprotect(range, hi - lo, PROT_READ | PROT_WRITE) == 0;
            for (const Site& s : sites) {
                if (!writable || s.stub_word == 0) {
                    ++left;
                    continue;
                }
                *s.at = s.stub_word;
                ++guarded;
            }
            if (mprotect(range, hi - lo, PROT_READ | PROT_EXEC) != 0) {
                MLR_LOGE(kTag, "Atomics: restoring r-x on %s failed (errno %d); its code will fault", sec.sectname.c_str(), errno);
            }
            __builtin___clear_cache(reinterpret_cast<char*>(host), reinterpret_cast<char*>(host + n));
        }
    }
    if (guarded || left || exclusive || constants) {
        MLR_LOGI(kTag, "Atomics: %zu atomic instructions of %s ask first whether their address is uncached GPU memory (stubs of "
                 "%zu KiB); %zu had no room for a stub in reach, %zu exclusive loads and %zu words among constants stay as they are",
                 guarded, img->parsed.path.c_str(), bytes / 1024, left, exclusive, constants);
    }
#else
    (void)img;
#endif
}

}  // namespace machlator::game
