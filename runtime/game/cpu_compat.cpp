#include "cpu_compat.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "../core/logger.hpp"
#include "../darwin/darwin_tsd.hpp"
#include "../loader/dyld_compat.hpp"
#include "stub_pool.hpp"
#include "tpidrro_inplace.hpp"
#include "verified_patch.hpp"

namespace machlator::game {
namespace {

constexpr const char* kTag = "MLR_RUN";

// LC_DATA_IN_CODE: the jump tables and constants the compiler put between the instructions. A word there that looks
// like a searched instruction is data, and patching it would change it.
class DataInCode {
public:
    explicit DataInCode(const loader::LoadedImage* img) {
        struct Entry {
            uint32_t offset;  // from the Mach-O header, which is mapped at img->base
            uint16_t length, kind;
        };
        const auto& lc = img->parsed.data_in_code;
        const uint8_t* at = img->parsed.slice_data();
        if (!at || lc.datasize < sizeof(Entry) ||
            static_cast<uint64_t>(lc.dataoff) + lc.datasize > img->parsed.slice_size) return;
        ranges_.reserve(lc.datasize / sizeof(Entry));
        for (size_t i = 0; i + sizeof(Entry) <= lc.datasize; i += sizeof(Entry)) {
            Entry e;
            std::memcpy(&e, at + lc.dataoff + i, sizeof(e));
            const uintptr_t lo = static_cast<uintptr_t>(img->base) + e.offset;
            ranges_.push_back({lo, lo + e.length});
        }
        std::sort(ranges_.begin(), ranges_.end());
    }
    bool covers(const void* p) const {
        const auto a = reinterpret_cast<uintptr_t>(p);
        auto it = std::upper_bound(ranges_.begin(), ranges_.end(), std::pair<uintptr_t, uintptr_t>{a, ~uintptr_t{0}});
        return it != ranges_.begin() && a < std::prev(it)->second;
    }

private:
    std::vector<std::pair<uintptr_t, uintptr_t>> ranges_;
};

// CPUs without FEAT_SHA3 (no HWCAP_SHA3; the game is built for Apple M1, which has it): the main binary uses EOR3
// (three-way vector XOR, 91 sites, e.g. the hash loop at 0x101027eb8) unconditionally, so such a phone dies with
// SIGILL ILL_ILLOPC the first time one runs (2026-12-04 crash report, thread redDispatcher5). Each EOR3 becomes a
// branch to a stub of two plain EORs (or one ORR) that branches back to the next instruction: same result, same
// registers, no flags touched. The stubs live in one page allocated within branch range (+-128 MiB) of every site,
// in the free gap nearest the sites (the game's __text is ~83 MiB). Sites are found by encoding in the image's instruction
// sections; the group is written whole or not at all (apply_patch_group compares every word first).
// CPUs without FEAT_FRINTTS (no HWCAP2_FRINT, ARMv8.2 cores such as Snapdragon 865 / 870 / 888): the main binary has 31
// vector FRINT32X (0x100fbc6bc.., 0x103f24aec..), each directly followed by FCVTZS to int32 (clang's lrintf). FRINT32X
// becomes FRINTX in place (same rounding mode and inexact flag, ARMv8.0): for values that fit in int32 the FCVTZS result
// is identical; outside int32 (undefined behaviour in the source) FCVTZS saturates instead of giving INT_MIN, and NaN
// gives 0 instead of INT_MIN. FRINT64X becomes FRINTX the same way. One word each, verified, no stubs.
void patch_frint_without_frintts(loader::LoadedImage* img) {
#if defined(__aarch64__)
#ifndef HWCAP2_FRINT
#define HWCAP2_FRINT (1 << 8)
#endif
    if ((getauxval(AT_HWCAP2) & HWCAP2_FRINT) != 0) return;
    const auto base = static_cast<uintptr_t>(img->base);
    const DataInCode data(img);
    std::vector<VerifiedInsnPatch> patches;
    for (const auto& seg : img->parsed.segments) {
        for (const auto& sec : seg.sections) {
            if ((sec.flags & 0x80000400u) == 0 || sec.size < 4) continue;
            auto* host = static_cast<const uint32_t*>(img->vm_to_host(sec.addr));
            if (!host) continue;
            const size_t n = static_cast<size_t>(sec.size / 4);
            for (size_t i = 0; i < n; ++i) {
                // FRINT32X / FRINT64X (vector, 2S / 4S / 2D): 0 Q 1 01110 0 sz 1 00001 1111o 10 Rn Rd
                if ((host[i] & 0xBFBFEC00u) == 0x2E21E800u && !data.covers(host + i)) {
                    const auto addr = reinterpret_cast<uintptr_t>(host + i);
                    patches.push_back({"frint32x_to_frintx", addr - base, host[i], (host[i] & ~0xF000u) | 0x9000u});
                }
            }
        }
    }
    if (patches.empty()) return;
    const bool ok = apply_patch_group(base, patches.data(), patches.size(), "frint_without_frintts");
    MLR_LOGI(kTag, "CPU without FRINTTS: %zu FRINT32X/FRINT64X instructions of the game %s", patches.size(),
             ok ? "now run as FRINTX" : "NOT patched (the game will stop with SIGILL when it runs one)");
#else
    (void)img;
#endif
}

void patch_eor3_without_sha3(loader::LoadedImage* img) {
#if defined(__aarch64__)
#ifndef HWCAP_SHA3
#define HWCAP_SHA3 (1 << 17)
#endif
    if ((getauxval(AT_HWCAP) & HWCAP_SHA3) != 0) return;
    const auto base = static_cast<uintptr_t>(img->base);
    struct Site {
        uintptr_t addr;
        uint32_t word;
    };
    const DataInCode data(img);
    std::vector<Site> sites;
    for (const auto& seg : img->parsed.segments) {
        for (const auto& sec : seg.sections) {
            if ((sec.flags & 0x80000400u) == 0 || sec.size < 4) continue;  // S_ATTR_(PURE|SOME)_INSTRUCTIONS
            auto* host = static_cast<const uint32_t*>(img->vm_to_host(sec.addr));
            if (!host) continue;
            const size_t n = static_cast<size_t>(sec.size / 4);
            for (size_t i = 0; i < n; ++i) {
                if ((host[i] & 0xFFE08000u) == 0xCE000000u && !data.covers(host + i)) {  // EOR3 Vd.16B, Vn.16B, Vm.16B, Va.16B
                    sites.push_back({reinterpret_cast<uintptr_t>(host + i), host[i]});
                }
            }
        }
    }
    if (sites.empty()) {
        MLR_LOGI(kTag, "CPU without SHA3: the game binary has no EOR3; nothing to patch");
        return;
    }
    uintptr_t lo = sites.front().addr, hi = sites.front().addr;
    for (const Site& s : sites) {
        lo = std::min(lo, s.addr);
        hi = std::max(hi, s.addr);
    }
    const uintptr_t page_sz = static_cast<uintptr_t>(getpagesize());
    const size_t bytes = ((sites.size() * 3 * 4) + page_sz - 1) & ~(page_sz - 1);
    uint32_t* pool = map_stub_pool(lo, hi, bytes);
    if (!pool) {
        MLR_LOGE(kTag, "CPU without SHA3: no free memory within branch range of the game's %zu EOR3 instructions; "
                 "the game will stop with SIGILL when it runs one", sites.size());
        return;
    }
    auto vec_eor = [](uint32_t d, uint32_t n, uint32_t m) { return 0x6E201C00u | (m << 16) | (n << 5) | d; };
    auto branch = [](uintptr_t from, uintptr_t to) {
        return 0x14000000u | (static_cast<uint32_t>((static_cast<intptr_t>(to) - static_cast<intptr_t>(from)) >> 2) &
                              0x03FFFFFFu);
    };
    std::vector<VerifiedInsnPatch> patches;
    patches.reserve(sites.size());
    uint32_t* w = pool;
    for (const Site& s : sites) {
        const uint32_t d = s.word & 31u, n = (s.word >> 5) & 31u, a = (s.word >> 10) & 31u, m = (s.word >> 16) & 31u;
        uint32_t* stub = w;
        if (d != a) {  // d = n ^ m (d may be n or m), then d ^= a (a untouched)
            *w++ = vec_eor(d, n, m);
            *w++ = vec_eor(d, d, a);
        } else if (d != m) {  // d is a: d ^= n, then d ^= m (m untouched)
            *w++ = vec_eor(d, d, n);
            *w++ = vec_eor(d, d, m);
        } else {  // d = a = m: n ^ a ^ a = n
            *w++ = 0x4EA01C00u | (n << 16) | (n << 5) | d;  // ORR Vd.16B, Vn.16B, Vn.16B (MOV)
        }
        *w = branch(reinterpret_cast<uintptr_t>(w), s.addr + 4);
        ++w;
        patches.push_back({"eor3_to_stub", s.addr - base, s.word, branch(s.addr, reinterpret_cast<uintptr_t>(stub))});
    }
    __builtin___clear_cache(reinterpret_cast<char*>(pool), reinterpret_cast<char*>(w));
    if (mprotect(pool, bytes, PROT_READ | PROT_EXEC) != 0) {
        MLR_LOGE(kTag, "CPU without SHA3: making the EOR3 stubs executable failed (errno %d); not patched", errno);
        munmap(pool, bytes);
        return;
    }
#if defined(PR_SET_VMA) && defined(PR_SET_VMA_ANON_NAME)
    prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, reinterpret_cast<uintptr_t>(pool), bytes,
          reinterpret_cast<uintptr_t>("machlator eor3 stubs"));
#endif
    const bool ok = apply_patch_group(base, patches.data(), patches.size(), "eor3_without_sha3");
    MLR_LOGI(kTag, "CPU without SHA3: %zu EOR3 instructions of the game %s (stubs at %p, %zu bytes)", sites.size(),
             ok ? "now run as two EORs" : "NOT patched (the game will stop with SIGILL when it runs one)",
             static_cast<void*>(pool), bytes);
    if (!ok) munmap(pool, bytes);  // nothing branches to the stubs: the group is written whole or not at all
#else
    (void)img;
#endif
}

}  // namespace

// The thread register of macOS. On Apple's arm64 systems TPIDRRO_EL0 holds the address of the running thread's
// table of thread-specific pointers (its low three bits a CPU number); slot 0 of the table is the thread itself. A
// program may read the register directly instead of calling pthread_getspecific: mimalloc inside Palworld (UE 5) does,
// 14 times, to tell threads apart (mrs x8, TPIDRRO_EL0; ldr x8, [x8]). On Android the register reads as zero, so the
// first such read is followed by a load from address 0 (logs 20261206_122521 and 122839: SIGSEGV addr 0 at
// _mi_heap_main_init + 0x30, in the static initializers).
// Each "mrs Xt, TPIDRRO_EL0" of an image (the executable and, since 0.1.89, every dylib and bundle it loads) becomes a
// branch to a stub that gives Xt the address of the thread's TSD table (darwin_tsd.cpp): 1024 pointers, slot 0 the
// table's own address (a value unique to the thread, as the original), slot k the value of the game's pthread key k.
// The table's address is kept in bionic's TLS_SLOT_APP (the slot Android leaves to applications); a thread that has
// none yet gets one on its first read, through mlr_tsd_slow below, which keeps every register and flag as the single
// instruction it stands for would.
#if defined(__aarch64__)
extern "C" __attribute__((used, visibility("hidden"))) void* mlr_tsd_thread_base_init() {
    return darwin::tsd_table();
}
// Called from a stub with blr x30; returns with ret. Keeps everything but x30 (the stub saved it).
__asm__(R"(
    .text
    .p2align 2
    .globl mlr_tsd_slow
    .hidden mlr_tsd_slow
    .type mlr_tsd_slow, %function
mlr_tsd_slow:
    sub sp, sp, #0x2c0
    stp x0, x1, [sp, #0x00]
    stp x2, x3, [sp, #0x10]
    stp x4, x5, [sp, #0x20]
    stp x6, x7, [sp, #0x30]
    stp x8, x9, [sp, #0x40]
    stp x10, x11, [sp, #0x50]
    stp x12, x13, [sp, #0x60]
    stp x14, x15, [sp, #0x70]
    stp x16, x17, [sp, #0x80]
    stp x18, x29, [sp, #0x90]
    mrs x0, nzcv
    mrs x1, fpcr
    mrs x2, fpsr
    stp x30, x0, [sp, #0xa0]
    stp x1, x2, [sp, #0xb0]
    stp q0, q1, [sp, #0xc0]
    stp q2, q3, [sp, #0xe0]
    stp q4, q5, [sp, #0x100]
    stp q6, q7, [sp, #0x120]
    stp q8, q9, [sp, #0x140]
    stp q10, q11, [sp, #0x160]
    stp q12, q13, [sp, #0x180]
    stp q14, q15, [sp, #0x1a0]
    stp q16, q17, [sp, #0x1c0]
    stp q18, q19, [sp, #0x1e0]
    stp q20, q21, [sp, #0x200]
    stp q22, q23, [sp, #0x220]
    stp q24, q25, [sp, #0x240]
    stp q26, q27, [sp, #0x260]
    stp q28, q29, [sp, #0x280]
    stp q30, q31, [sp, #0x2a0]
    bl mlr_tsd_thread_base_init
    ldp q0, q1, [sp, #0xc0]
    ldp q2, q3, [sp, #0xe0]
    ldp q4, q5, [sp, #0x100]
    ldp q6, q7, [sp, #0x120]
    ldp q8, q9, [sp, #0x140]
    ldp q10, q11, [sp, #0x160]
    ldp q12, q13, [sp, #0x180]
    ldp q14, q15, [sp, #0x1a0]
    ldp q16, q17, [sp, #0x1c0]
    ldp q18, q19, [sp, #0x1e0]
    ldp q20, q21, [sp, #0x200]
    ldp q22, q23, [sp, #0x220]
    ldp q24, q25, [sp, #0x240]
    ldp q26, q27, [sp, #0x260]
    ldp q28, q29, [sp, #0x280]
    ldp q30, q31, [sp, #0x2a0]
    ldp x1, x2, [sp, #0xb0]
    msr fpcr, x1
    msr fpsr, x2
    ldp x30, x0, [sp, #0xa0]
    msr nzcv, x0
    ldp x18, x29, [sp, #0x90]
    ldp x16, x17, [sp, #0x80]
    ldp x14, x15, [sp, #0x70]
    ldp x12, x13, [sp, #0x60]
    ldp x10, x11, [sp, #0x50]
    ldp x8, x9, [sp, #0x40]
    ldp x6, x7, [sp, #0x30]
    ldp x4, x5, [sp, #0x20]
    ldp x2, x3, [sp, #0x10]
    ldp x0, x1, [sp, #0x00]
    add sp, sp, #0x2c0
    ret
    .size mlr_tsd_slow, .-mlr_tsd_slow
)");
extern "C" void mlr_tsd_slow();
#endif

namespace {

struct TpidrroSite {
    uintptr_t addr;
    uint32_t word;
};

struct TpidrroCluster {
    size_t first, count;
    size_t bytes;
    uint32_t* pool;
};

// One pool for every TPIDRRO_EL0 read of Cronos' 376-MiB executable cannot be mapped: 10 reads sit over 26 KiB at
// +13 MiB, 4 more over 6 KiB at +155 MiB, and the window in branch reach of both ends lies inside the image's own
// contiguous reservation. The reads are grouped before allocation. A gap of one whole reach is a split point: the pool
// can no longer be before the lower site or after the upper one (map_stub_pool's tests are strict, and the pool's own
// bytes count), so sites of one contiguous image would leave it only the reservation between them. The geometric test
// is the existence condition of that window: hi - lo + bytes must be strictly below twice the reach. Hollow Knight's
// 118 reads are close together, make one group and take the old one-pool path.
constexpr intptr_t kTpidrroBranchRange = (128ll << 20) - (1 << 20);  // map_stub_pool's B reach, margin included
constexpr size_t kTpidrroStubWords = 14;

size_t tpidrro_pool_bytes(size_t count, size_t page_sz) {
    return ((count * kTpidrroStubWords * 4) + page_sz - 1) & ~(page_sz - 1);
}

bool tpidrro_pool_possible(uintptr_t lo, uintptr_t hi, size_t bytes) {
    return static_cast<uint64_t>(hi - lo) + bytes < 2 * static_cast<uint64_t>(kTpidrroBranchRange);
}

// (first, count) ranges of the sorted sites. Greedy is enough for the geometric part: the first edge that no longer
// fits is where the next range must start. Ranges that fit and still find no free memory are halved below.
std::vector<std::pair<size_t, size_t>> plan_tpidrro_clusters(const std::vector<TpidrroSite>& sites, size_t page_sz) {
    std::vector<std::pair<size_t, size_t>> ranges;
    size_t first = 0;
    for (size_t i = 1; i < sites.size(); ++i) {
        const size_t count = i - first + 1;
        const bool gap_forces_inside = sites[i].addr - sites[i - 1].addr >= static_cast<uintptr_t>(kTpidrroBranchRange);
        const bool impossible = !tpidrro_pool_possible(sites[first].addr, sites[i].addr,
                                                       tpidrro_pool_bytes(count, page_sz));
        if (!gap_forces_inside && !impossible) continue;
        ranges.push_back({first, i - first});
        first = i;
    }
    ranges.push_back({first, sites.size() - first});
    return ranges;
}

// A range can be geometrically fine and still have no free gap: its whole window may be occupied. Halving it widens
// the window; a one-site range already has the widest window B allows, so failure there is the real one.
bool map_tpidrro_cluster(const std::vector<TpidrroSite>& sites, size_t first, size_t count, size_t page_sz,
                         std::vector<TpidrroCluster>& mapped) {
    const size_t bytes = tpidrro_pool_bytes(count, page_sz);
    const uintptr_t lo = sites[first].addr;
    const uintptr_t hi = sites[first + count - 1].addr;
    if (uint32_t* pool = map_stub_pool(lo, hi, bytes)) {
        mapped.push_back({first, count, bytes, pool});
        return true;
    }
    if (count == 1) return false;
    const size_t left = count / 2;
    return map_tpidrro_cluster(sites, first, left, page_sz, mapped) &&
           map_tpidrro_cluster(sites, first + left, count - left, page_sz, mapped);
}

void unmap_tpidrro_clusters(std::vector<TpidrroCluster>& clusters) {
    for (TpidrroCluster& c : clusters) {
        if (c.pool) munmap(c.pool, c.bytes);
        c.pool = nullptr;
    }
}

#if defined(__aarch64__)
// No stub pool fits (tpidrro_inplace.hpp): every read and its load are rewritten in place, or nothing is.
void patch_tpidrro_reads_in_place(loader::LoadedImage* img, const std::vector<TpidrroSite>& sites,
                                  const std::vector<tpidrro::Range>& text, size_t skipped) {
#ifndef __ANDROID__
    // glibc keeps no thread id beside the thread pointer (tpidrro_inplace.hpp reads Bionic's).
    MLR_LOGE(kTag, "Mac thread register: no free memory within branch range of the game's %zu reads of TPIDRRO_EL0; NOT "
             "patched (the game will stop at the first read)", sites.size());
    return;
#endif
    const auto base = static_cast<uintptr_t>(img->base);
    std::vector<uintptr_t> addrs;
    addrs.reserve(sites.size());
    for (const TpidrroSite& s : sites) addrs.push_back(s.addr);
    const tpidrro::Result plan = tpidrro::plan_in_place(addrs, text);
    if (!plan.ok) {
        MLR_LOGE(kTag, "Mac thread register: no free memory within branch range of the game's %zu reads of TPIDRRO_EL0, "
                 "and they cannot be rewritten in place (%s%s0x%llx); NOT patched (the game will stop at the first read)",
                 sites.size(), plan.why ? plan.why : "?", plan.failed_site ? " at +" : ", +",
                 static_cast<unsigned long long>(plan.failed_site ? plan.failed_site - base : 0));
        return;
    }
    std::vector<VerifiedInsnPatch> patches;
    patches.reserve(plan.patches.size());
    for (const tpidrro::Patch& p : plan.patches) {
        patches.push_back({"tpidrro_read_in_place", p.addr - base, p.expected, p.replacement});
    }
    const bool ok = apply_patch_group(base, patches.data(), patches.size(), "mac_thread_register");
    MLR_LOGI(kTag, "Mac thread register: %zu reads of TPIDRRO_EL0 in %s %s (no stub pool in branch range: rewritten in "
             "place to Bionic's thread id, %zu loads, %zu through outlined code, %zu unused)%s", sites.size(),
             img->parsed.path.c_str(), ok ? "now get a per-thread value" : "NOT patched (the game will stop at the first read)",
             plan.loads, plan.outlined, plan.dead, skipped ? "; some reads into x30 / xzr were left" : "");
}
#endif

#if defined(__aarch64__)
// Every read goes through a stub of its own, in pools within branch range. False: there is no room for such a pool and
// nothing was changed. `writable`: the code is memory the program can still write (nothing runs there yet).
bool stub_tpidrro_reads(uintptr_t base, const std::string& where, std::vector<TpidrroSite>& sites, size_t skipped,
                        bool writable) {
    constexpr uint32_t kNop = 0xD503201Fu;
    if (sites.empty() && skipped == 0) return true;
    if (sites.empty()) {
        MLR_LOGW(kTag, "Mac thread register: %zu reads of TPIDRRO_EL0 into xzr are left as they are", skipped);
        return true;
    }
    if (!darwin::tsd_slot_usable()) {
        MLR_LOGE(kTag, "Mac thread register: the game reads TPIDRRO_EL0 %zu times, but Android's application TLS slot is "
                 "already in use in this process; NOT patched (the game will stop at the first read)", sites.size());
        return true;
    }
    std::sort(sites.begin(), sites.end(), [](const TpidrroSite& a, const TpidrroSite& b) { return a.addr < b.addr; });
    const size_t page_sz = static_cast<size_t>(getpagesize());
    std::vector<TpidrroCluster> clusters;
    for (const auto& [first, count] : plan_tpidrro_clusters(sites, page_sz)) {
        if (map_tpidrro_cluster(sites, first, count, page_sz, clusters)) continue;
        unmap_tpidrro_clusters(clusters);
        return false;
    }
    auto branch = [](uintptr_t from, uintptr_t to) {
        return 0x14000000u | (static_cast<uint32_t>((static_cast<intptr_t>(to) - static_cast<intptr_t>(from)) >> 2) &
                              0x03FFFFFFu);
    };
    const uint64_t slow = reinterpret_cast<uint64_t>(&mlr_tsd_slow);
    std::vector<VerifiedInsnPatch> patches;
    patches.reserve(sites.size());
    for (TpidrroCluster& c : clusters) {
        uint32_t* w = c.pool;
        const size_t end = c.first + c.count;
        for (size_t i = c.first; i < end; ++i) {
            const TpidrroSite& s = sites[i];
            const uint32_t t = s.word & 31u;
            uint32_t* stub = w;
            const uint32_t read_tls = 0xD53BD040u | t;                  // mrs Xt, TPIDR_EL0
            const uint32_t load_slot = 0xF9400800u | (t << 5) | t;      // ldr Xt, [Xt, #16]   (TLS_SLOT_APP)
            w[0] = read_tls;
            w[1] = load_slot;
            w[2] = 0xB5000000u | (9u << 5) | t;                         // cbnz Xt, -> w[11]
            w[3] = 0xD10403FFu;                                         // sub sp, sp, #0x100  (clear of the red zone)
            // A read into x30 itself: what x30 held is gone anyway.
            w[4] = t == 30u ? kNop : 0xF90003FEu;                       // str x30, [sp]
            w[5] = 0x58000000u | (7u << 5) | 30u;                       // ldr x30, w[12]
            w[6] = 0xD63F03C0u;                                         // blr x30             (mlr_tsd_slow)
            w[7] = t == 30u ? kNop : 0xF94003FEu;                       // ldr x30, [sp]
            w[8] = 0x910403FFu;                                         // add sp, sp, #0x100
            w[9] = read_tls;
            w[10] = load_slot;
            w[11] = branch(reinterpret_cast<uintptr_t>(w + 11), s.addr + 4);
            w[12] = static_cast<uint32_t>(slow);
            w[13] = static_cast<uint32_t>(slow >> 32);
            w += kTpidrroStubWords;
            patches.push_back({"tpidrro_read_to_stub", s.addr - base, s.word,
                               branch(s.addr, reinterpret_cast<uintptr_t>(stub))});
        }
        __builtin___clear_cache(reinterpret_cast<char*>(c.pool), reinterpret_cast<char*>(w));
    }
    for (const TpidrroCluster& c : clusters) {
        if (mprotect(c.pool, c.bytes, PROT_READ | PROT_EXEC) == 0) continue;
        MLR_LOGE(kTag, "Mac thread register: making the stubs executable failed (errno %d); not patched", errno);
        unmap_tpidrro_clusters(clusters);
        return true;
    }
#if defined(PR_SET_VMA) && defined(PR_SET_VMA_ANON_NAME)
    for (const TpidrroCluster& c : clusters) {
        prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, reinterpret_cast<uintptr_t>(c.pool), c.bytes,
              reinterpret_cast<uintptr_t>("machlator tsd stubs"));
    }
#endif
    bool ok = true;
    if (writable) {
        for (const VerifiedInsnPatch& p : patches) *reinterpret_cast<uint32_t*>(base + p.vm_off) = p.replacement;
    } else {
        ok = apply_patch_group(base, patches.data(), patches.size(), "mac_thread_register");
    }
    if (clusters.size() == 1) {
        const TpidrroCluster& c = clusters.front();
        MLR_LOGI(kTag, "Mac thread register: %zu reads of TPIDRRO_EL0 in %s %s (stubs at %p, %zu bytes)%s", sites.size(),
                 where.c_str(),
                 ok ? "now get this runtime's per-thread table" : "NOT patched (the game will stop at the first read)",
                 static_cast<void*>(c.pool), c.bytes, skipped ? "; some reads into xzr were left" : "");
    } else {
        std::string pool_list;
        for (const TpidrroCluster& c : clusters) {
            char one[64];
            std::snprintf(one, sizeof(one), "%s%p, %zu bytes", pool_list.empty() ? "" : "; ",
                          static_cast<void*>(c.pool), c.bytes);
            pool_list += one;
        }
        MLR_LOGI(kTag, "Mac thread register: %zu reads of TPIDRRO_EL0 in %s %s (stubs in %zu pools: %s)%s", sites.size(),
                 where.c_str(),
                 ok ? "now get this runtime's per-thread table" : "NOT patched (the game will stop at the first read)",
                 clusters.size(), pool_list.c_str(), skipped ? "; some reads into xzr were left" : "");
    }
    if (!ok) unmap_tpidrro_clusters(clusters);  // nothing branches to the stubs: the group is written whole or not at all
    return true;
}
#endif

void patch_tpidrro_reads(loader::LoadedImage* img) {
#if defined(__aarch64__)
    const auto base = static_cast<uintptr_t>(img->base);
    std::vector<TpidrroSite> sites;
    size_t skipped = 0;
    std::vector<tpidrro::Range> text;
    const DataInCode data(img);
    for (const auto& seg : img->parsed.segments) {
        for (const auto& sec : seg.sections) {
            if ((sec.flags & 0x80000400u) == 0 || sec.size < 4) continue;  // S_ATTR_(PURE|SOME)_INSTRUCTIONS
            auto* host = static_cast<const uint32_t*>(img->vm_to_host(sec.addr));
            if (!host) continue;
            const size_t n = static_cast<size_t>(sec.size / 4);
            text.push_back({reinterpret_cast<uintptr_t>(host), reinterpret_cast<uintptr_t>(host + n)});
            for (size_t i = 0; i < n; ++i) {
                if ((host[i] & 0xFFFFFFE0u) != 0xD53BD060u || data.covers(host + i)) continue;  // mrs Xt, TPIDRRO_EL0
                if ((host[i] & 31u) == 31u) {  // xzr: reads nothing
                    ++skipped;
                    continue;
                }
                sites.push_back({reinterpret_cast<uintptr_t>(host + i), host[i]});
            }
        }
    }
    if (stub_tpidrro_reads(base, img->parsed.path, sites, skipped, false)) return;
    // In place there is no room for a read into x30 (tpidrro_inplace.hpp): those stay.
    skipped += std::erase_if(sites, [](const TpidrroSite& s) { return (s.word & 31u) == 30u; });
    if (!sites.empty()) patch_tpidrro_reads_in_place(img, sites, text, skipped);
#else
    (void)img;
#endif
}

}  // namespace

void apply_cpu_compat_patches(loader::LoadedImage* img) {
    patch_eor3_without_sha3(img);
    patch_frint_without_frintts(img);
    patch_tpidrro_reads(img);
}

void patch_memory_made_executable(void* addr, size_t len) {
#if defined(__aarch64__)
    const uintptr_t page = static_cast<uintptr_t>(getpagesize());
    const uintptr_t lo = reinterpret_cast<uintptr_t>(addr) & ~(page - 1);
    const uintptr_t hi = (reinterpret_cast<uintptr_t>(addr) + len + page - 1) & ~(page - 1);
    if (len == 0 || mprotect(reinterpret_cast<void*>(lo), hi - lo, PROT_READ | PROT_WRITE) != 0) return;
    std::vector<TpidrroSite> sites;
    size_t skipped = 0;
    for (auto* w = reinterpret_cast<const uint32_t*>(lo); w < reinterpret_cast<const uint32_t*>(hi); ++w) {
        if ((*w & 0xFFFFFFE0u) != 0xD53BD060u) continue;  // mrs Xt, TPIDRRO_EL0
        if ((*w & 31u) == 31u) {
            ++skipped;
        } else {
            sites.push_back({reinterpret_cast<uintptr_t>(w), *w});
        }
    }
    char where[96];
    std::snprintf(where, sizeof(where), "code the program made itself (%p, %zu KiB)", addr, len / 1024);
    if (!stub_tpidrro_reads(lo, where, sites, skipped, true)) {
        MLR_LOGE(kTag, "Mac thread register: no free memory within branch range of the %zu reads of TPIDRRO_EL0 in %s; "
                 "NOT patched (the program will stop at the first read)", sites.size(), where);
    }
#else
    (void)addr;
    (void)len;
#endif
}

// Clang compiles C++ acquire loads for Apple M1 to LDAPR, which a core may complete before an earlier STLR; an LDAR it
// may not. Unity 2021.3's threaded command stream announces that it sleeps with a release store, then checks for work
// with an acquire load: reordered, both threads sleep for ever (A Short Hike freezes at its first frame). LDAR takes
// the same operands. LDAPUR (with an offset) has no one-word equivalent and is only counted.
void strengthen_acquire_loads(loader::LoadedImage* img) {
#if defined(__aarch64__)
    const DataInCode data(img);
    const uintptr_t page_sz = static_cast<uintptr_t>(getpagesize());
    size_t rewritten = 0, refused = 0, with_offset = 0;
    std::vector<uint32_t*> sites;
    for (const auto& seg : img->parsed.segments) {
        // Mach-O r-x (VM_PROT_READ | VM_PROT_EXECUTE, the same bits): its pages are given r-x back below.
        if (seg.initprot != (PROT_READ | PROT_EXEC)) continue;
        for (const auto& sec : seg.sections) {
            if ((sec.flags & 0x80000400u) == 0 || sec.size < 4) continue;  // S_ATTR_(PURE|SOME)_INSTRUCTIONS
            auto* host = static_cast<uint32_t*>(img->vm_to_host(sec.addr));
            if (!host) continue;
            const size_t n = static_cast<size_t>(sec.size / 4);
            sites.clear();
            for (size_t i = 0; i < n; ++i) {
                const uint32_t w = host[i];
                // LDAPR / LDAPRB / LDAPRH: size 111000 101 11111 110000 Rn Rt
                const bool ldapr = (w & 0x3FFFFC00u) == 0x38BFC000u;
                // LDAPUR and its byte, halfword and signed forms: size 011001 opc 0 imm9 00 Rn Rt, opc 00 is STLUR
                const bool ldapur = (w & 0x3F200C00u) == 0x19000000u && (w & 0x00C00000u) != 0;
                if ((!ldapr && !ldapur) || data.covers(host + i)) continue;
                if (ldapr) {
                    sites.push_back(host + i);
                } else {
                    ++with_offset;
                }
            }
            if (sites.empty()) continue;
            // One mprotect pair for the section; apply_patch_group would make one per page.
            const uintptr_t lo = reinterpret_cast<uintptr_t>(host) & ~(page_sz - 1);
            const uintptr_t hi = (reinterpret_cast<uintptr_t>(host + n) + page_sz - 1) & ~(page_sz - 1);
            auto* range = reinterpret_cast<void*>(lo);
            if (mprotect(range, hi - lo, PROT_READ | PROT_WRITE) == 0) {
                // LDAR / LDARB / LDARH: size 001000 110 11111 111111 Rn Rt
                for (uint32_t* p : sites) *p = (*p & 0xC00003FFu) | 0x08DFFC00u;
                rewritten += sites.size();
            } else {
                MLR_LOGW(kTag, "Acquire loads: mprotect(%s, RW) failed (errno %d)", sec.sectname.c_str(), errno);
                refused += sites.size();
            }
            if (mprotect(range, hi - lo, PROT_READ | PROT_EXEC) != 0) {
                MLR_LOGE(kTag, "Acquire loads: restoring r-x on %s failed (errno %d); its code will fault",
                         sec.sectname.c_str(), errno);
            }
            __builtin___clear_cache(reinterpret_cast<char*>(host), reinterpret_cast<char*>(host + n));
        }
    }
    if (rewritten) {
        MLR_LOGI(kTag, "Acquire loads: %zu LDAPR in %s now run as LDAR", rewritten, img->parsed.path.c_str());
    }
    if (refused || with_offset) {
        MLR_LOGW(kTag, "Acquire loads in %s: %zu LDAPR NOT patched, %zu LDAPUR left as they are",
                 img->parsed.path.c_str(), refused, with_offset);
    }
#else
    (void)img;
#endif
}

}  // namespace machlator::game
