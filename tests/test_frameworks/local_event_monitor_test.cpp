// a local event monitor's block lives until its handler returns, and a monitor removed by an earlier handler
// does not run later in the same event. The runner compiles this with the production monitor functions, which use
// the real runtime/frameworks/local_event_monitors.hpp unit.

#include "../../runtime/frameworks/local_event_monitors.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

inline void mlr_test_log(...) {}
#define MLR_LOGI(...) mlr_test_log(__VA_ARGS__)
constexpr const char* kTag = "test";
constexpr const char* kInputTag = "test-input";

namespace machlator::objc {
struct ObjcClass {};
struct ObjcObject {
    ObjcClass* isa = nullptr;
};
inline ObjcClass* lookup_class(const char*) {
    static ObjcClass c;
    return &c;
}
inline ObjcObject* alloc_object(ObjcClass* cls, size_t) {
    return new ObjcObject{cls};
}
}  // namespace machlator::objc
namespace objc = machlator::objc;

struct FakeBlock {
    void* isa = nullptr;
    int flags = 0;
    int reserved = 0;
    void* invoke = nullptr;
    std::atomic<int> refs{0};
    std::atomic<int> releases{0};
};

extern "C" void* darwin_Block_copy(void* blk) {
    if (blk) static_cast<FakeBlock*>(blk)->refs.fetch_add(1, std::memory_order_acq_rel);
    return blk;
}
extern "C" void darwin_Block_release(void* blk) {
    if (!blk) return;
    auto* b = static_cast<FakeBlock*>(blk);
    if (b->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        b->releases.fetch_add(1, std::memory_order_acq_rel);
    }
}

constexpr uint64_t kEvKeyDown = 10;
constexpr uint64_t kEvKeyUp = 11;

struct NSEventObj : machlator::objc::ObjcObject {
    uint64_t type = kEvKeyDown;
};
machlator::objc::ObjcClass* g_cls_nsevent = machlator::objc::lookup_class("NSEvent");

bool input_path_first(const std::string&) { return false; }
const char* event_selector(uint64_t) { return "keyDown:"; }

namespace machlator::frameworks {
namespace {
#include "local_monitor_production.inc"
}  // namespace
}  // namespace machlator::frameworks

using machlator::frameworks::add_local_event_monitor;
using machlator::frameworks::apply_local_monitors;
using machlator::frameworks::remove_event_monitor;

namespace {

int g_failed = 0;
int g_checks = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

void* first_invoke(void* blk, void* ev);
void* second_invoke(void* blk, void* ev);
void* waiting_invoke(void* blk, void* ev);

FakeBlock g_first{nullptr, 0, 0, reinterpret_cast<void*>(&first_invoke)};
FakeBlock g_second{nullptr, 0, 0, reinterpret_cast<void*>(&second_invoke)};
FakeBlock g_waiting{nullptr, 0, 0, reinterpret_cast<void*>(&waiting_invoke)};
void* g_first_handle = nullptr;
void* g_second_handle = nullptr;
bool g_first_released_before_return = false;
int g_second_calls = 0;
std::atomic<bool> g_waiting_inside{false};
std::atomic<bool> g_waiting_removed{false};
std::atomic<bool> g_waiting_released_before_return{false};

void* first_invoke(void* blk, void* ev) {
    remove_event_monitor(g_first_handle);
    g_first_released_before_return = static_cast<FakeBlock*>(blk)->releases.load(std::memory_order_acquire) != 0;
    remove_event_monitor(g_second_handle);
    return ev;
}
void* second_invoke(void*, void* ev) {
    ++g_second_calls;
    return ev;
}
void* waiting_invoke(void* blk, void* ev) {
    g_waiting_inside.store(true, std::memory_order_release);
    while (!g_waiting_removed.load(std::memory_order_acquire)) std::this_thread::yield();
    if (static_cast<FakeBlock*>(blk)->releases.load(std::memory_order_acquire) != 0) {
        g_waiting_released_before_return.store(true, std::memory_order_release);
    }
    return ev;
}

}  // namespace

int main() {
    // The first handler removes itself and the next monitor. Neither removal may affect the call already running,
    // and the next monitor has lost its turn.
    {
        g_first_handle = add_local_event_monitor(~0ull, &g_first);
        g_second_handle = add_local_event_monitor(~0ull, &g_second);
        NSEventObj ev;
        ev.isa = g_cls_nsevent;
        ev.type = kEvKeyDown;
        apply_local_monitors(&ev);
        check(!g_first_released_before_return,
              "a block removed by its own handler is not released before that handler returns");
        check(g_second_calls == 0, "a monitor removed by an earlier handler is not called for the same event");
    }

    // The same lifetime rule when another thread removes the monitor while its handler is running.
    {
        void* handle = add_local_event_monitor(~0ull, &g_waiting);
        NSEventObj ev;
        ev.isa = g_cls_nsevent;
        ev.type = kEvKeyDown;
        std::thread pump([&] { apply_local_monitors(&ev); });
        while (!g_waiting_inside.load(std::memory_order_acquire)) std::this_thread::yield();
        remove_event_monitor(handle);
        g_waiting_removed.store(true, std::memory_order_release);
        pump.join();
        check(!g_waiting_released_before_return.load(std::memory_order_acquire),
              "a block removed on another thread is not released before its handler returns");
    }

    std::printf("local event monitor: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
