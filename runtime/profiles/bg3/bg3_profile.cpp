// Baldur's Gate 3 (Larian, Mac build 4.1.1.7854485 from Steam): native optimizations and the hooks its image upgrades
// need. Addresses, original instruction words and the patches themselves come from bg3mfx 0.10.0 (Andrew's MIT-licensed
// mod for the Mac game, https://github.com/AndrewTriesToCode/bg3mfx; see THIRD_PARTY_NOTICES.md). Everything here is
// tied to one executable: its LC_UUID and every original word are checked first, and another build runs unchanged.
//
//   idle        workers, the job scheduler and the frame limiter sleep instead of spinning;
//   slices      per-thread slices of the frame's uniform buffer instead of one contended lock per draw;
//   anim        optimized kernels for the Granny animation functions (bit-identical results);
//   ssao        both SSAO blur passes run with their own direction;
//   shadowpass  the sun's shadow maps are rendered once per view instead of twice;
//   shadowmask  the sun shadow mask reads the G-buffer normal (dotted slopes; metal_runtime_bg3fx.inl swaps the shader);
//   temporal    sub-pixel jitter for the temporal upscaler that replaces FSR 1 (metal_runtime_bg3fx.inl);
//
// Each one can be turned off by its word in the environment variable MACHLATOR_BG3_OFF or in <data folder>/bg3_off.txt
// (words separated by spaces, commas or lines; "all" turns everything off).

#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "../../core/logger.hpp"
#include "../../game/game_profile.hpp"
#include "../../game/game_runner.hpp"
#include "../../game/verified_patch.hpp"
#include "../../graphics/metal/metal_bg3fx.hpp"
#include "../../loader/macho_mapper.hpp"

#if defined(__aarch64__)
#pragma STDC FP_CONTRACT OFF
#include "granny_kernels.h"
#endif

extern "C" void darwin_os_unfair_lock_lock_with_flags(uint32_t* lock, uint32_t flags);
extern "C" void darwin_os_unfair_lock_unlock(uint32_t* lock);

namespace machlator::profiles::bg3 {
namespace {

using game::GameImage;
using game::GameProfile;
using game::ProfileRegistration;

constexpr const char* kTag = "MLR_BG3";

// The unslid addresses below are offsets from here; the mapped image starts at g_base.
constexpr uint64_t kImageBase = 0x100000000ULL;
constexpr uint8_t kUuid[16] = {0xC3, 0xC0, 0x9F, 0xA4, 0xED, 0xA7, 0x31, 0xAB,
                               0x91, 0x65, 0x9E, 0xFD, 0x02, 0x88, 0xCB, 0xB6};
constexpr uint32_t kCommandBytes = 0x1b28;
// Zero bytes between the load commands and the first section: the branch islands live there.
constexpr uint64_t kIslands = 0x100004000ULL;
constexpr uint64_t kIslandJitter = kIslands + 0x000;   // 3 x 64 bytes
constexpr uint64_t kIslandIdle = kIslands + 0x0c0;     // 24
constexpr uint64_t kIslandAlloc = kIslands + 0x0e0;    // 16
constexpr uint64_t kIslandReset = kIslands + 0x0f0;    // 40
constexpr uint64_t kIslandSsao = kIslands + 0x120;     // 20

uintptr_t g_base = 0;

uintptr_t host(uint64_t vm) { return g_base + static_cast<uintptr_t>(vm - kImageBase); }

template <class T>
T rd(const void* p, size_t off) {
    T v;
    std::memcpy(&v, static_cast<const char*>(p) + off, sizeof(v));
    return v;
}

uint32_t b_word(uint64_t from, uint64_t to) {
    return 0x14000000u | (static_cast<uint32_t>((static_cast<int64_t>(to) - static_cast<int64_t>(from)) >> 2) & 0x03FFFFFFu);
}
uint32_t bl_word(uint64_t from, uint64_t to) { return b_word(from, to) | 0x80000000u; }

// The words of one feature; written whole or not at all (apply_patch_group).
struct Patch {
    const char* name;
    std::vector<game::VerifiedInsnPatch> words;

    void word(uint64_t vm, uint32_t expected, uint32_t replacement) {
        words.push_back({name, vm - kImageBase, expected, replacement});
    }
    void code(uint64_t vm, const std::vector<uint32_t>& expected, const std::vector<uint32_t>& replacement) {
        for (size_t i = 0; i < expected.size(); ++i) {
            const uint32_t now = i < replacement.size() ? replacement[i] : expected[i];
            word(vm + 4 * i, expected[i], now);
        }
    }
    void island(uint64_t vm, const std::vector<uint32_t>& replacement) {
        code(vm, std::vector<uint32_t>(replacement.size(), 0u), replacement);
    }
    bool apply() const { return game::apply_patch_group(g_base, words.data(), words.size(), name); }
};

void push_ptr(std::vector<uint32_t>& code, const void* p) {
    const auto v = reinterpret_cast<uint64_t>(p);
    code.push_back(static_cast<uint32_t>(v));
    code.push_back(static_cast<uint32_t>(v >> 32));
}
template <class F>
const void* fn_ptr(F* f) {
    return reinterpret_cast<const void*>(f);
}

// Replaces a pointer in a data page (a vtable entry, a function pointer) that must hold `expected`. The page stays
// writable: the image is private memory.
bool swap_pointer(const char* what, uint64_t slot_vm, uint64_t expected_vm, const void* now, void** original) {
    auto* slot = reinterpret_cast<void**>(host(slot_vm));
    if (*slot != reinterpret_cast<void*>(host(expected_vm))) {
        MLR_LOGW(kTag, "%s: the pointer at 0x%llx is %p, not this build's function; left alone", what,
                 static_cast<unsigned long long>(slot_vm), *slot);
        return false;
    }
    const uintptr_t page = static_cast<uintptr_t>(getpagesize());
    if (mprotect(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(slot) & ~(page - 1)), page, PROT_READ | PROT_WRITE) != 0) {
        MLR_LOGW(kTag, "%s: making the pointer's page writable failed (errno %d)", what, errno);
        return false;
    }
    if (original) *original = *slot;
    __atomic_store_n(slot, const_cast<void*>(now), __ATOMIC_RELEASE);
    return true;
}

// --- idle: sleeping instead of spinning ---------------------------------------------------------------------------------
// An idle worker polls the job queues for 500 us before it sleeps, the scheduler thread yield-spins for 101 us after
// every wake, and GameClock::CapFrame (the server's 30 Hz tick and the client's frame cap) fills each wait with yields.
// Here the first two sleep at once and the third sleeps in 250 us steps, so it still runs queued jobs between them, until
// 200 us before its deadline. The mach clock of the Darwin layer is CLOCK_MONOTONIC in nanoseconds.
constexpr int64_t kCapPollNs = 250000, kCapTailNs = 1000000, kCapMarginNs = 200000;

int64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}
void sleep_until(int64_t ns) {
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(ns / 1000000000LL);
    ts.tv_nsec = static_cast<long>(ns % 1000000000LL);
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
}
void cap_idle(const char* clock, int64_t target_us) {
    const int64_t now = mono_ns();
    if (!rd<uint8_t>(clock, 0x10)) return sleep_until(now + kCapPollNs);
    const int64_t deadline = rd<int64_t>(clock, 0x8) + target_us * 1000;
    if (deadline - now > kCapTailNs + kCapPollNs) return sleep_until(now + kCapPollNs);
    const int64_t wake = deadline - kCapMarginNs;
    if (wake <= now) {
        sched_yield();
        return;
    }
    sleep_until(wake);
}

bool install_idle() {
    if (rd<uint32_t>(reinterpret_cast<void*>(host(0x1064d1c54ULL)), 0) != 0x9a9fc11bu) return false;
    Patch p{"bg3 idle", {}};
    std::vector<uint32_t> island = {0xaa1303e0u, 0xaa1b03e1u, 0x58000050u, 0xd61f0200u};  // x0 = x19, x1 = x27, jump
    push_ptr(island, fn_ptr(&cap_idle));
    p.island(kIslandIdle, island);
    p.word(0x10655389cULL, 0xf9401669u, 0xd2800009u);  // WorkerThreadWorker::DoWork: no polling budget
    for (const uint64_t vm : {0x106551aecULL, 0x106551c84ULL}) {  // WorkerThreadScheduler::DoWork: no yield window
        p.code(vm, {0x529150e9u, 0x72a00029u}, {0x52800009u, 0xd503201fu});
    }
    p.word(0x1064d1e94ULL, 0x944bed7fu, bl_word(0x1064d1e94ULL, kIslandIdle));  // CapFrame's pthread_yield_np
    return p.apply();
}

// --- slices: the frame's uniform buffer ----------------------------------------------------------------------------------
// Every draw's constants come from one bump offset behind one lock of the MetalRenderer (+0x8, offset +0x2090). The two
// busiest of its inlined copies take theirs from a 16 KiB slice per thread, itself reserved through the game's lock, so
// all other sites keep working; BeginFrame's reset starts a new generation and retires the slices.
struct alignas(64) FrameState {
    std::atomic<uint64_t> generation{0};
    std::atomic<uint64_t> last_offset{0};
} g_frame_state;
static_assert(sizeof(std::atomic<uint64_t>) == 8 && offsetof(FrameState, last_offset) == 8);
constexpr uint64_t kSliceBytes = 16384;
struct Slice {
    const char* renderer = nullptr;
    uint64_t generation = 0, next = 0, end = 0;
};
thread_local Slice t_slice;

uint64_t slice_alloc(char* renderer, uint64_t size) {
    const uint64_t generation = g_frame_state.generation.load(std::memory_order_acquire);
    Slice& s = t_slice;
    uint64_t at = (s.next + 15) & ~15ULL;
    if (s.renderer != renderer || s.generation != generation || at + size > s.end) {
        const uint64_t bytes = std::max<uint64_t>(kSliceBytes, (size + 15) & ~15ULL);
        auto* lock = reinterpret_cast<uint32_t*>(renderer + 0x8);
        auto* offset = reinterpret_cast<uint64_t*>(renderer + 0x2090);
        darwin_os_unfair_lock_lock_with_flags(lock, 0);
        at = (*offset + 15) & ~15ULL;
        *offset = at + bytes;
        darwin_os_unfair_lock_unlock(lock);
        s = {renderer, generation, at, at + bytes};
    }
    s.next = at + size;
    return at;
}

bool install_slices() {
    constexpr uint64_t kBind = 0x105d07dc0ULL, kBindResume = 0x105d07ffcULL, kSetup = 0x1060e0174ULL,
                       kSetupResume = 0x1060e01a8ULL, kReset = 0x10645da54ULL;
    Patch p{"bg3 slices", {}};
    std::vector<uint32_t> alloc = {0x58000050u, 0xd61f0200u};  // ldr x16, #8; br x16
    push_ptr(alloc, fn_ptr(&slice_alloc));
    p.island(kIslandAlloc, alloc);
    // x17 = the frame's end; str q0 (the game's reset); last_offset = x17; generation += 1 (release)
    std::vector<uint32_t> reset = {0xf9504a91u, 0x3d882680u, 0x580000d0u, 0xf9000611u, 0xf9400211u,
                                   0x91000631u, 0xc89ffe11u, 0xd65f03c0u};
    push_ptr(reset, &g_frame_state);
    p.island(kIslandReset, reset);
    p.code(kBind,
           {0xf9401c39u, 0x91002334u, 0xaa1403e0u, 0x946b1509u, 0xf9504b28u, 0x4b0803e9u, 0x92400d29u, 0x8b080138u,
            0x8b150308u, 0xf9104b28u, 0xaa1403e0u, 0x946b1504u, 0xf9406fe1u, 0x14000082u},
           {0xf9401c39u, 0x91002334u, 0xaa1903e0u, 0xaa1503e1u, bl_word(kBind + 16, kIslandAlloc), 0xaa0003f8u, 0xf9406fe1u,
            b_word(kBind + 28, kBindResume)});
    p.code(kSetup,
           {0xf9500277u, 0x9107e2fbu, 0xaa1b03e0u, 0x945bb41cu, 0xf95142e8u, 0x4b0803e9u, 0x92400d29u, 0x8b08013cu,
            0x8b180388u, 0xf91142e8u, 0xaa1303f7u, 0xaa1b03e0u, 0x945bb416u},
           {0xf9500268u, 0x9107c100u, 0xaa1803e1u, bl_word(kSetup + 12, kIslandAlloc), 0xaa0003fcu, 0xaa1303f7u,
            b_word(kSetup + 24, kSetupResume)});
    p.word(kReset, 0x3d882680u, bl_word(kReset, kIslandReset));
    return p.apply();
}

// --- ssao: the second blur pass ran in the first one's direction, and the reverse ------------------------------------------
bool install_ssao() {
    constexpr uint64_t kBind = 0x1061086c8ULL;
    const std::vector<uint32_t> original = {0x91002260u, 0x52800115u, 0x52800501u, 0x52800102u, 0x940e7a50u,
                                            0xf9000414u, 0x9000bb48u, 0x3dc2e500u, 0x3d800400u, 0x52801fe8u,
                                            0x39008008u, 0x39000015u, 0x1400000eu};
    std::vector<uint32_t> now = original;
    now[1] = 0x528000f5u;  // op 0x07: a buffer, not the dynamic buffer whose slot is looked up at replay
    now[5] = bl_word(kBind + 20, kIslandSsao);
    Patch p{"bg3 ssao", {}};
    p.island(kIslandSsao, {0xb9402a89u, 0x12000529u, 0xf8695a89u, 0xf9000409u, 0xd65f03c0u});
    p.code(kBind, original, now);
    return p.apply();
}

// --- anim: Granny, which the game links unoptimized -------------------------------------------------------------------------
#if defined(__aarch64__)
namespace gk = BG3MFXGranny;
void multiply4x3(float* d, const float* a, const float* b) { gk::Multiply4x3(d, a, b); }
void multiply4x3_transpose(float* d, const float* a, const float* b) { gk::Multiply4x3Transpose(d, a, b); }
void full_world_pose(const void* t, const float* parent, float* r) { gk::BuildFullWorldPoseOnly(t, parent, r); }
void composite_transpose(const float* inv, const float* world, float* r) {
    gk::BuildSingleCompositeFromWorldPoseTranspose(inv, world, r);
}
void quaternion3x3(float* d, const float* q) { gk::MatrixEqualsQuaternion3x3(d, q); }
void curve_d4n_k16(const void* c, int i, int n, float* k, float* v, const float* id) {
    gk::CurveExtractKnotValuesD4nK16uC15u(c, i, n, k, v, id);
}
void curve_d4n_k8(const void* c, int i, int n, float* k, float* v, const float* id) {
    gk::CurveExtractKnotValuesD4nK8uC7u(c, i, n, k, v, id);
}
void curve_d3_k8(const void* c, int i, int n, float* k, float* v, const float* id) {
    gk::CurveExtractKnotValuesD3K8uC8u(c, i, n, k, v, id);
}
int find_knot_u8(int n, const uint8_t* k, uint8_t v) { return gk::FindKnotInteger(n, k, v); }
int find_knot_u16(int n, const uint16_t* k, uint16_t v) { return gk::FindKnotInteger(n, k, v); }
int find_knot_u32(int n, const uint32_t* k, uint32_t v) { return gk::FindKnotInteger(n, k, v); }
void normalize4(float* v) { gk::Normalize4(v); }
void normalize_test4(float* v) { gk::NormalizeWithTest4(v); }
void quadratic(float t0, float t1, float t2, float t3, float t, float* c0, float* c1, float* c2) {
    gk::QuadraticCoefficients(t0, t1, t2, t3, t, c0, c1, c2);
}
void bspline_2x4n(const float* ti, const float* pi, float t, float* r) { gk::SampleBSpline2x4n(ti, pi, t, r); }
void bspline_2x3(const float* ti, const float* pi, float t, float* r) { gk::SampleBSpline2x3(ti, pi, t, r); }
void multiply3x3(float* d, const float* a, const float* b) { gk::MatrixMultiply3x3(d, a, b); }
void composite4x4(const void* t, float* d) { gk::BuildCompositeTransform4x4(t, d); }
void composite_buffer(const void* skeleton, const void* pose, const int* idx, int n, float* out) {
    gk::BuildIndexedCompositeBufferTransposed(skeleton, pose, idx, n, out);
}

bool install_anim() {
    struct Slot {
        uint64_t vm, original;
        const void* hook;
    };
    const Slot slots[] = {
        {0x1088ad5b8ULL, 0x100746c48ULL, fn_ptr(&multiply4x3)},
        {0x1088ad5c0ULL, 0x100746ff4ULL, fn_ptr(&multiply4x3_transpose)},
        {0x1088ad5a0ULL, 0x1007274e4ULL, fn_ptr(&full_world_pose)},
        {0x1088ad5b0ULL, 0x1007275a8ULL, fn_ptr(&composite_transpose)},
    };
    for (const Slot& s : slots) {
        if (rd<uint64_t>(reinterpret_cast<void*>(host(s.vm)), 0) != host(s.original)) {
            MLR_LOGW(kTag, "anim: the function pointer at 0x%llx is not Granny's generic one", static_cast<unsigned long long>(s.vm));
            return false;
        }
    }
    if (std::memcmp(reinterpret_cast<void*>(host(0x10785a5a0ULL)), gk::ScaleOffsetTableBits, sizeof(gk::ScaleOffsetTableBits)) != 0) {
        MLR_LOGW(kTag, "anim: Granny's scale / offset table differs");
        return false;
    }
    const auto* identity = reinterpret_cast<const float*>(host(0x1088aab70ULL));
    for (int i = 0; i < 256; ++i) {
        if (identity[i] != static_cast<float>(i)) {
            MLR_LOGW(kTag, "anim: Granny's identity table differs at %d (%f)", i, static_cast<double>(identity[i]));
            return false;
        }
    }
    const std::vector<uint32_t> knot = {0xd100c3ffu, 0xa9027bfdu, 0x910083fdu, 0xb81fc3a0u};
    const std::vector<uint32_t> spline = {0xd10183ffu, 0xa9057bfdu, 0x910143fdu, 0xf81f83a0u};
    const std::vector<uint32_t> frame80 = {0xd10203ffu, 0xa9077bfdu, 0x9101c3fdu, 0xf81f83a0u};
    struct Entry {
        uint64_t vm;
        std::vector<uint32_t> original;
        const void* hook;
    };
    const Entry entries[] = {
        {0x100745068ULL, {0xd10103ffu, 0xf9001fe0u, 0xf9001be1u, 0xf9401be8u}, fn_ptr(&quaternion3x3)},
        {0x100739804ULL, {0xd10303ffu, 0xa90b7bfdu, 0x9102c3fdu, 0xb003e808u}, fn_ptr(&curve_d4n_k16)},
        {0x10073945cULL, {0xd10303ffu, 0xa90b7bfdu, 0x9102c3fdu, 0xb003e808u}, fn_ptr(&curve_d4n_k8)},
        {0x100733528ULL, frame80, fn_ptr(&curve_d3_k8)},
        {0x100741888ULL, knot, fn_ptr(&find_knot_u8)},
        {0x1007417d4ULL, knot, fn_ptr(&find_knot_u16)},
        {0x100741720ULL, knot, fn_ptr(&find_knot_u32)},
        {0x10072823cULL, {0xd10083ffu, 0xa9017bfdu, 0x910043fdu, 0xf90007e0u}, fn_ptr(&normalize4)},
        {0x100742e20ULL, {0xd100c3ffu, 0xa9027bfdu, 0x910083fdu, 0xf81f83a0u}, fn_ptr(&normalize_test4)},
        {0x100727644ULL, {0xd10183ffu, 0xa9057bfdu, 0x910143fdu, 0xbc1fc3a0u}, fn_ptr(&quadratic)},
        {0x100728a78ULL, spline, fn_ptr(&bspline_2x4n)},
        {0x1007286e4ULL, spline, fn_ptr(&bspline_2x3)},
        {0x100745238ULL, {0xd100c3ffu, 0xf90017e0u, 0xf90013e1u, 0xf9000fe2u}, fn_ptr(&multiply3x3)},
        {0x100757f4cULL, {0xd10203ffu, 0xa9077bfdu, 0x9101c3fdu, 0xf003e708u}, fn_ptr(&composite4x4)},
        {0x10075a1bcULL, frame80, fn_ptr(&composite_buffer)},
    };
    Patch p{"bg3 anim", {}};
    for (const Entry& e : entries) {
        std::vector<uint32_t> jump = {0x58000050u, 0xd61f0200u};
        push_ptr(jump, e.hook);
        p.code(e.vm, e.original, jump);
    }
    if (!p.apply()) return false;
    bool all = true;
    for (const Slot& s : slots) all &= swap_pointer("anim", s.vm, s.original, s.hook, nullptr);
    return all;
}
#else
bool install_anim() { return false; }
#endif

// --- shadowpass: one sun shadow stage per view ---------------------------------------------------------------------------------
// BaseApp::InitFrameStages(view) adds a view's render stages in packs, and passes the Shadow pack twice: two
// CascadedShadowBuffer stages draw the same cascades into the same maps. The second one is dropped; the stages that read
// the maps look up the first. All calls for one view come in a row on one thread.
struct Span {
    const uint8_t *begin, *end;
};
using AddSpanFn = void (*)(void* app, void* view, const Span* span);
AddSpanFn g_add_span = nullptr;
constexpr uint64_t kFullScreenPack = 0x10789ffc0ULL, kShadowPack = 0x10789ffc3ULL, kFirstPack = 0x10789ffc4ULL;
struct ViewPacks {
    void* view = nullptr;
    bool shadow = false;
};
thread_local ViewPacks t_packs;
std::atomic<uint32_t> g_dropped_shadow{0};

void add_span(void* app, void* view, const Span* span) {
    const auto at = reinterpret_cast<uintptr_t>(span->begin);
    const size_t n = static_cast<size_t>(span->end - span->begin);
    if ((at == host(kFirstPack) && n == 7) || (at == host(kFullScreenPack) && n == 3)) {
        t_packs = {view, false};
    } else if (at == host(kShadowPack) && n == 1 && t_packs.view == view) {
        if (t_packs.shadow) {
            if (g_dropped_shadow.fetch_add(1, std::memory_order_relaxed) < 4) {
                MLR_LOGI(kTag, "shadowpass: the second sun shadow stage of view %p left out", view);
            }
            return;
        }
        t_packs.shadow = true;
    }
    g_add_span(app, view, span);
}

bool install_shadowpass() {
    static constexpr uint8_t kPacks[] = {0x19, 0x45, 0x07, 0x02, 0x47, 0x08, 0x48, 0x35, 0x1e, 0x05, 0x0b};
    if (std::memcmp(reinterpret_cast<void*>(host(kFullScreenPack)), kPacks, sizeof(kPacks)) != 0) {
        MLR_LOGW(kTag, "shadowpass: the stage packs differ");
        return false;
    }
    if (rd<uint64_t>(reinterpret_cast<void*>(host(0x1086a5408ULL)), 0) != host(0x100bd6ce0ULL)) {
        MLR_LOGW(kTag, "shadowpass: App's vtable differs");
        return false;
    }
    g_add_span = reinterpret_cast<AddSpanFn>(host(0x105d1aa80ULL));
    return swap_pointer("shadowpass", 0x1086a5410ULL, 0x105d1aa80ULL, fn_ptr(&add_span), nullptr);
}

// --- shadowmask: the G-buffer normal at fragment texture 6 of the shadow mask pass ----------------------------------------------
struct TextureBindingInfo {  // rf::TextureBindingInfo
    void* texture;
    uint8_t view[16];
};
static_assert(sizeof(TextureBindingInfo) == 24);
struct Binding {  // rf::sb::Binding: a slot per stage, 0xff = none
    uint8_t bytes[9];
};
using StartRecordingFn = void (*)(void* stage);
using GetTextureSrvFn = void (*)(TextureBindingInfo* out, void* scene_graph, uint32_t hash, int32_t slice, int32_t view);
using SetTextureSafeFn = void (*)(void* list, Binding binding, const TextureBindingInfo* info);
StartRecordingFn g_start_recording = nullptr;

void start_recording(void* stage) {
    if (rd<uint8_t>(stage, 0x18)) {  // a disabled stage cancels its list: nothing may be queued in it
        void* scene_graph = rd<void*>(rd<void*>(stage, 0x10), 0);
        TextureBindingInfo normal{};
        reinterpret_cast<GetTextureSrvFn>(host(0x1064410ccULL))(&normal, scene_graph, 0x4c0d1b61u, -1, 0);
        const Binding slot6 = {{0x01, 0xff, 0xff, 0xff, 0xff, 6, 0xff, 0xff, 0xff}};
        reinterpret_cast<SetTextureSafeFn>(host(0x10642c5c0ULL))(static_cast<char*>(stage) + 0x30, slot6, &normal);
    }
    g_start_recording(stage);
}

bool install_shadowmask() {
    g_start_recording = reinterpret_cast<StartRecordingFn>(host(0x1060d914cULL));
    return swap_pointer("shadowmask", 0x10885c8b0ULL, 0x1060d914cULL, fn_ptr(&start_recording), nullptr);
}

// --- temporal: the jitter sequence -------------------------------------------------------------------------------------------------
// The game's TAA takes its sub-pixel offset from a table of eight. A temporal upscaler needs more of them (Halton 2, 3;
// the count grows with the ratio), in views that an enabled FSR step upscales; all others keep the game's.
float halton(unsigned index, unsigned base) {
    float value = 0.0f, weight = 1.0f;
    while (index) {
        weight /= static_cast<float>(base);
        value += weight * static_cast<float>(index % base);
        index /= base;
    }
    return value;
}

bool upscaled_view(const void* view) {
    void* const* stages = rd<void* const*>(view, 0x20);
    const uint32_t count = rd<uint32_t>(view, 0x2c);
    if (!stages || count > 256) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const void* stage = stages[i];
        if (!stage || rd<uint64_t>(stage, 0) != host(0x10886b5a0ULL) || !rd<uint8_t>(stage, 0x18)) continue;
        void* const* steps = rd<void* const*>(stage, 0x2150);
        const uint32_t n = rd<uint32_t>(stage, 0x215c);
        if (!steps || n > 256) return false;
        for (uint32_t j = 0; j < n; ++j) {
            if (steps[j] && rd<uint64_t>(steps[j], 0) == host(0x10886c380ULL)) return rd<uint8_t>(steps[j], 0x18) != 0;
        }
    }
    return false;
}

struct JitterChoice {
    void *frame = nullptr, *camera = nullptr;
    uint64_t size = 0;
    uint32_t index = 0, phases = 8;
    bool own = false, valid = false;
};
std::mutex g_jitter_mtx;
std::map<const void*, JitterChoice> g_jitter;

extern "C" __attribute__((used, visibility("hidden"))) uint64_t mlr_bg3_jitter_sample(const void* view, uint64_t original) {
    if (!view) return original;
    void* frame = rd<void*>(view, 0x2050);
    void* camera = rd<void*>(view, 0x21d8);
    if (!frame || !camera) return original;
    const uint32_t index = rd<uint32_t>(frame, 8) + rd<uint32_t>(frame, 12);
    const uint64_t size = rd<uint64_t>(view, 0x2180);
    std::lock_guard lock(g_jitter_mtx);
    if (g_jitter.size() > 64 && !g_jitter.count(view)) g_jitter.clear();
    JitterChoice& c = g_jitter[view];
    // A view asks several times per frame: its first answer holds for the frame.
    if (!c.valid || c.frame != frame || c.camera != camera || c.index != index || c.size != size) {
        c = {frame, camera, size, index, 8, false, true};
        if (gfx::metal::bg3fx_temporal_on() && !rd<uint8_t>(camera, 0xa) && upscaled_view(view)) {
            const void* settings = rd<void*>(reinterpret_cast<void*>(host(0x108af4118ULL)), 0);
            const unsigned quality = settings ? rd<uint8_t>(settings, 0x98) : 2;
            static constexpr uint32_t kPhases[] = {14, 18, 24, 32};
            if (quality < 4) {
                c.phases = kPhases[quality];  // 8 per output pixel
                c.own = true;
            }
        }
    }
    if (!c.own) return original;
    const float sample[2] = {halton(index % c.phases + 1, 2), halton(index % c.phases + 1, 3)};
    uint64_t bits;
    std::memcpy(&bits, sample, 8);
    return bits;
}

#if defined(__aarch64__)
// Entered from an island in place of `ldr dN, [x9, w8, uxtw #3]` in the middle of a function: x16 / x17 are on the stack,
// x17 is the island's return point. Every other register, NZCV and FPSR survive; only dN changes (as the load does).
#define MLR_BG3_JITTER(name, reg, view)                                                                              \
    __asm__(".text\n.p2align 2\n.hidden " name "\n.globl " name "\n" name ":\n"                                      \
            "ldr d" reg ", [x9, w8, uxtw #3]\nsub sp, sp, #784\n"                                                    \
            "stp x0, x1, [sp, #0]\nstp x2, x3, [sp, #16]\nstp x4, x5, [sp, #32]\nstp x6, x7, [sp, #48]\n"            \
            "stp x8, x9, [sp, #64]\nstp x10, x11, [sp, #80]\nstp x12, x13, [sp, #96]\nstp x14, x15, [sp, #112]\n"    \
            "stp x16, x17, [sp, #128]\nstp x18, x19, [sp, #144]\nstp x20, x21, [sp, #160]\n"                         \
            "stp x22, x23, [sp, #176]\nstp x24, x25, [sp, #192]\nstp x26, x27, [sp, #208]\n"                         \
            "stp x28, x29, [sp, #224]\nstr x30, [sp, #240]\nmrs x16, nzcv\nstr x16, [sp, #248]\n"                    \
            "mrs x16, fpsr\nstr x16, [sp, #768]\n"                                                                   \
            "stp q0, q1, [sp, #256]\nstp q2, q3, [sp, #288]\nstp q4, q5, [sp, #320]\nstp q6, q7, [sp, #352]\n"       \
            "stp q8, q9, [sp, #384]\nstp q10, q11, [sp, #416]\nstp q12, q13, [sp, #448]\nstp q14, q15, [sp, #480]\n" \
            "stp q16, q17, [sp, #512]\nstp q18, q19, [sp, #544]\nstp q20, q21, [sp, #576]\n"                         \
            "stp q22, q23, [sp, #608]\nstp q24, q25, [sp, #640]\nstp q26, q27, [sp, #672]\n"                         \
            "stp q28, q29, [sp, #704]\nstp q30, q31, [sp, #736]\n" view "\nfmov x1, d" reg "\n"                      \
            "bl mlr_bg3_jitter_sample\nstr x0, [sp, #(256 + " reg " * 16)]\n"                                        \
            "ldp q0, q1, [sp, #256]\nldp q2, q3, [sp, #288]\nldp q4, q5, [sp, #320]\nldp q6, q7, [sp, #352]\n"       \
            "ldp q8, q9, [sp, #384]\nldp q10, q11, [sp, #416]\nldp q12, q13, [sp, #448]\nldp q14, q15, [sp, #480]\n" \
            "ldp q16, q17, [sp, #512]\nldp q18, q19, [sp, #544]\nldp q20, q21, [sp, #576]\n"                         \
            "ldp q22, q23, [sp, #608]\nldp q24, q25, [sp, #640]\nldp q26, q27, [sp, #672]\n"                         \
            "ldp q28, q29, [sp, #704]\nldp q30, q31, [sp, #736]\nldr x16, [sp, #768]\nmsr fpsr, x16\n"               \
            "ldr x16, [sp, #248]\nmsr nzcv, x16\n"                                                                   \
            "ldp x0, x1, [sp, #0]\nldp x2, x3, [sp, #16]\nldp x4, x5, [sp, #32]\nldp x6, x7, [sp, #48]\n"            \
            "ldp x8, x9, [sp, #64]\nldp x10, x11, [sp, #80]\nldp x12, x13, [sp, #96]\nldp x14, x15, [sp, #112]\n"    \
            "ldp x16, x17, [sp, #128]\nldp x18, x19, [sp, #144]\nldp x20, x21, [sp, #160]\n"                         \
            "ldp x22, x23, [sp, #176]\nldp x24, x25, [sp, #192]\nldp x26, x27, [sp, #208]\n"                         \
            "ldp x28, x29, [sp, #224]\nldr x30, [sp, #240]\nadd sp, sp, #784\nbr x17\n")
MLR_BG3_JITTER("mlr_bg3_jitter_projection", "3", "mov x0, x20");
MLR_BG3_JITTER("mlr_bg3_jitter_camera", "1", "mov x0, x20");
MLR_BG3_JITTER("mlr_bg3_jitter_velocity", "0", "ldr x0, [x19, #8]");
extern "C" void mlr_bg3_jitter_projection();
extern "C" void mlr_bg3_jitter_camera();
extern "C" void mlr_bg3_jitter_velocity();

bool install_temporal() {
    if (rd<uint64_t>(reinterpret_cast<void*>(host(0x10886b5b0ULL)), 0) != host(0x10608f590ULL)) {
        MLR_LOGW(kTag, "temporal: the post-processing stage's vtable differs");
        return false;
    }
    struct Site {
        uint64_t vm;
        uint32_t load;
        void (*wrapper)();
    };
    const Site sites[3] = {{0x105f8bdc8ULL, 0xfc685923u, &mlr_bg3_jitter_projection},
                           {0x105f8af84ULL, 0xfc685921u, &mlr_bg3_jitter_camera},
                           {0x106253924ULL, 0xfc685920u, &mlr_bg3_jitter_velocity}};
    Patch p{"bg3 temporal", {}};
    for (int i = 0; i < 3; ++i) {
        const uint64_t stub = kIslandJitter + 64u * static_cast<uint64_t>(i);
        // stp x16, x17, [sp, #-16]!; adr x17, #24; ldr x16, #12; br x16; nop; .quad wrapper; ldp x16, x17, [sp], #16; b
        std::vector<uint32_t> code = {0xa9bf47f0u, 0x100000d1u, 0x58000070u, 0xd61f0200u, 0xd503201fu};
        push_ptr(code, fn_ptr(sites[i].wrapper));
        code.push_back(0xa8c147f0u);
        code.push_back(b_word(stub + 32, sites[i].vm + 4));
        p.island(stub, code);
        p.word(sites[i].vm, sites[i].load, b_word(sites[i].vm, stub));
    }
    return p.apply();
}
#else
bool install_temporal() { return false; }
#endif

// --- The switches ----------------------------------------------------------------------------------------------------------------------
std::set<std::string> words_of(const std::string& text) {
    std::set<std::string> out;
    std::string w;
    for (const char ch : text + " ") {
        if (std::isalnum(static_cast<unsigned char>(ch))) {
            w.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        } else if (!w.empty()) {
            out.insert(w);
            w.clear();
        }
    }
    return out;
}

bool supported_build() {
    const auto* h = reinterpret_cast<const uint8_t*>(g_base);
    if (rd<uint32_t>(h, 0) != 0xfeedfacfu) return false;
    const uint32_t ncmds = rd<uint32_t>(h, 16), bytes = rd<uint32_t>(h, 20);
    if (bytes != kCommandBytes) return false;
    size_t at = 32;
    for (uint32_t i = 0; i < ncmds && at + 8 <= 32u + bytes; ++i) {
        const uint32_t cmd = rd<uint32_t>(h, at), size = rd<uint32_t>(h, at + 4);
        if (cmd == 0x1b && size >= 24) return std::memcmp(h + at + 8, kUuid, 16) == 0;
        if (size < 8) return false;
        at += size;
    }
    return false;
}

class Bg3Profile final : public GameProfile {
public:
    const char* id() const override { return "bg3"; }
    const char* bundle_id() const override { return "com.larian.bg3"; }
    bool whole_core_set(const game::RunnerConfig&) const override { return true; }
    const char* display_name() const override { return "Baldur's Gate 3"; }
    const char* bundle_name() const override { return "Baldur's Gate 3.app"; }
    const char* executable_name() const override { return "Baldur's Gate 3"; }

    void image_ready(const GameImage& img) override {
        if (!img.image) return;
        g_base = static_cast<uintptr_t>(img.image->base);
        if (!supported_build()) {
            MLR_LOGW(kTag, "This executable is not build 4.1.1.7854485: the game runs without the BG3 optimizations");
            return;
        }
        std::string text;
        if (const char* env = std::getenv("MACHLATOR_BG3_OFF")) text = env;
        if (img.cfg) {
            std::ifstream f(img.cfg->data_dir + "/bg3_off.txt");
            std::stringstream s;
            s << f.rdbuf();
            text += " " + s.str();
        }
        // The launcher's switches (Debug -> Runtime switches) for the two choices a player is asked to try.
        const auto unticked = [](const char* name) {
            const char* v = std::getenv(name);
            return v && std::strcmp(v, "0") == 0;
        };
        if (unticked("MACHLATOR_BG3_SLICES")) text += " slices";
        if (unticked("MACHLATOR_BG3_PATCHES")) text += " all";
        const std::set<std::string> off = words_of(text);
        struct Feature {
            const char* word;
            bool (*install)();
        };
        const Feature features[] = {{"idle", &install_idle},           {"slices", &install_slices},
                                    {"anim", &install_anim},           {"ssao", &install_ssao},
                                    {"shadowpass", &install_shadowpass}, {"shadowmask", &install_shadowmask},
                                    {"temporal", &install_temporal}};
        std::string line;
        bool mask = false, temporal = false;
        for (const Feature& f : features) {
            const bool wanted = !off.count("all") && !off.count(f.word);
            const bool on = wanted && f.install();
            line += std::string(line.empty() ? "" : ", ") + f.word + (on ? " on" : wanted ? " NOT INSTALLED" : " off (by choice)");
            if (f.install == &install_shadowmask) mask = on;
            if (f.install == &install_temporal) temporal = on;
        }
        gfx::metal::bg3fx_enable(mask, temporal);
        MLR_LOGI(kTag, "Baldur's Gate 3 4.1.1.7854485 (optimizations from bg3mfx 0.10.0): %s", line.c_str());
    }
};

Bg3Profile g_profile;
ProfileRegistration g_registration(&g_profile);

}  // namespace
}  // namespace machlator::profiles::bg3
