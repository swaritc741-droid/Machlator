// invalidating a CFRunLoopObserver takes it out of every run loop and mode, a fired one-shot observer leaves too,
// and an invalid observer cannot be added. The runner compiles this with the production observer functions, which use
// the real runtime/frameworks/runloop_observer_registry.hpp unit.

#include "../../runtime/frameworks/runloop_observer_registry.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

inline void mlr_test_logw(...) {}
#define MLR_LOGW(...) mlr_test_logw(__VA_ARGS__)
constexpr const char* kTag = "test";

namespace machlator::objc {
struct ObjcClass {};
struct ObjcObject {
    ObjcClass* isa = nullptr;
    virtual ~ObjcObject() = default;
};
inline ObjcClass* lookup_class(const char*) {
    static ObjcClass c;
    return &c;
}
inline std::unordered_map<ObjcObject*, int>& counts() {
    static std::unordered_map<ObjcObject*, int> c;
    return c;
}
inline std::mutex& counts_mtx() {
    static std::mutex m;
    return m;
}
template <typename T>
T* make_object(ObjcClass* cls) {
    T* obj = new T;
    obj->isa = cls;
    std::lock_guard lock(counts_mtx());
    counts()[obj] = 1;
    return obj;
}
inline ObjcClass* object_class(void* obj) {
    return obj ? static_cast<ObjcObject*>(obj)->isa : nullptr;
}
inline void retain_object(ObjcObject* obj) {
    if (!obj) return;
    std::lock_guard lock(counts_mtx());
    ++counts()[obj];
}
inline void release_object(ObjcObject* obj) {
    if (!obj) return;
    ObjcObject* gone = nullptr;
    {
        std::lock_guard lock(counts_mtx());
        auto it = counts().find(obj);
        if (it == counts().end()) return;
        if (--it->second == 0) {
            counts().erase(it);
            gone = obj;
        }
    }
    delete gone;
}
inline int test_retain_count(ObjcObject* obj) {
    std::lock_guard lock(counts_mtx());
    auto it = counts().find(obj);
    return it == counts().end() ? 0 : it->second;
}
}  // namespace machlator::objc
namespace objc = machlator::objc;

namespace machlator::x86 {
template <typename Fn>
struct Callable {
    Fn fn;
    template <typename... Args>
    auto operator()(Args... args) const { return fn(args...); }
};
template <typename Fn>
Callable<Fn> callable(Fn fn) { return Callable<Fn>{fn}; }
}  // namespace machlator::x86
namespace x86 = machlator::x86;

struct FakeBlock {
    void* isa = nullptr;
    int flags = 0;
    int reserved = 0;
    void (*invoke)(void*) = nullptr;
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

std::string cf_string_utf8(void* s) { return s ? static_cast<const char*>(s) : ""; }
constexpr char kDefaultMode[] = "kCFRunLoopDefaultMode";

namespace machlator::frameworks {
struct RlObserver;
struct RunLoopObj : machlator::objc::ObjcObject {
    std::mutex mtx;
    std::vector<std::pair<RlObserver*, std::string>> observers;
};
inline RunLoopObj* as_run_loop(void* rl) { return static_cast<RunLoopObj*>(rl); }
inline bool mode_matches(const std::string& added, const std::string& running) { return added == running; }

#include "runloop_observer_production.inc"
}  // namespace machlator::frameworks

using machlator::frameworks::RunLoopObj;

using machlator::frameworks::RlObserver;
using machlator::frameworks::compat_cf_runloop_add_observer;
using machlator::frameworks::compat_cf_runloop_observer_create_with_handler;
using machlator::frameworks::compat_cf_runloop_observer_invalidate;
using machlator::frameworks::compat_cf_runloop_remove_observer;
using machlator::frameworks::g_cls_rl_observer;
using machlator::frameworks::kActivityBeforeWaiting;
using machlator::frameworks::perform_activity;

namespace {

int g_failed = 0;
int g_checks = 0;

void eq(size_t got, size_t want, const char* what) {
    ++g_checks;
    if (got != want) {
        ++g_failed;
        std::printf("FAIL: %s: got %zu, want %zu\n", what, got, want);
    }
}

int g_calls = 0;
void observer_invoke(void*, void*, unsigned long) { ++g_calls; }
FakeBlock g_block{nullptr, 0, 0, reinterpret_cast<void (*)(void*)>(&observer_invoke)};

constexpr char kOtherMode[] = "OtherMode";
void* mode_ptr(const char* mode) { return const_cast<char*>(mode); }

RlObserver* make_observer(bool repeats) {
    return static_cast<RlObserver*>(compat_cf_runloop_observer_create_with_handler(
        nullptr, kActivityBeforeWaiting, repeats, 0, &g_block));
}
size_t observer_count(RunLoopObj& rl, RlObserver* o) {
    std::lock_guard lock(rl.mtx);
    return static_cast<size_t>(std::count_if(rl.observers.begin(), rl.observers.end(),
                                             [&](const auto& entry) { return entry.first == o; }));
}

}  // namespace

int main() {
    g_cls_rl_observer = machlator::objc::lookup_class("__NSCFRunLoopObserver");

    // Explicit invalidation removes every mode in every run loop, and each list reference is released exactly once.
    {
        RunLoopObj first, second;
        RlObserver* o = make_observer(true);
        compat_cf_runloop_add_observer(&first, o, mode_ptr(kDefaultMode));
        compat_cf_runloop_add_observer(&first, o, mode_ptr(kOtherMode));
        compat_cf_runloop_add_observer(&second, o, mode_ptr(kDefaultMode));
        eq(static_cast<size_t>(machlator::objc::test_retain_count(o)), 4, "test setup: three run-loop references are taken");
        compat_cf_runloop_observer_invalidate(o);
        eq(observer_count(first, o) + observer_count(second, o), 0,
           "an invalidated observer leaves every run loop and mode");
        eq(static_cast<size_t>(machlator::objc::test_retain_count(o)), 1,
           "invalidation releases each run-loop reference once");
        machlator::objc::release_object(o);
    }

    // Adding an already invalid observer is a no-op.
    {
        RunLoopObj rl;
        RlObserver* o = make_observer(true);
        compat_cf_runloop_observer_invalidate(o);
        compat_cf_runloop_add_observer(&rl, o, mode_ptr(kDefaultMode));
        eq(observer_count(rl, o), 0, "adding an invalid observer does nothing");
        eq(static_cast<size_t>(machlator::objc::test_retain_count(o)), 1,
           "adding an invalid observer takes no reference");
        machlator::objc::release_object(o);
    }

    // A one-shot observer that has fired is invalid in the same way: it does not stay in the list.
    {
        RunLoopObj rl;
        RlObserver* o = make_observer(false);
        compat_cf_runloop_add_observer(&rl, o, mode_ptr(kDefaultMode));
        perform_activity(&rl, kActivityBeforeWaiting, kDefaultMode);
        eq(static_cast<size_t>(g_calls), 1, "test setup: the one-shot observer fired");
        eq(observer_count(rl, o), 0, "a fired one-shot observer leaves the run loop");
        eq(static_cast<size_t>(machlator::objc::test_retain_count(o)), 1,
           "the fired one-shot observer's run-loop reference is released");
        machlator::objc::release_object(o);
    }

    // An observer with a function instead of a block: called with what it was made with, which is released with it.
    {
        static int s_called = 0, s_released = 0;
        int info = 0;
        machlator::frameworks::RlObserverContext ctx{0, &info, nullptr, +[](const void*) { ++s_released; }, nullptr};
        RunLoopObj rl;
        auto* o = static_cast<RlObserver*>(machlator::frameworks::compat_cf_runloop_observer_create(
            nullptr, kActivityBeforeWaiting, false, 0,
            +[](void*, unsigned long activity, void* to) { s_called += activity == kActivityBeforeWaiting, ++*static_cast<int*>(to); }, &ctx));
        compat_cf_runloop_add_observer(&rl, o, mode_ptr(kDefaultMode));
        perform_activity(&rl, kActivityBeforeWaiting, kDefaultMode);
        perform_activity(&rl, kActivityBeforeWaiting, kDefaultMode);
        eq(static_cast<size_t>(s_called), 1, "a function that is called once");
        eq(static_cast<size_t>(info), 1, "with its own pointer");
        eq(observer_count(rl, o), 0, "and then leaves the run loop");
        machlator::objc::release_object(o);
        eq(static_cast<size_t>(s_released), 1, "the pointer is released with the observer");
    }

    // Explicit removal of one mode leaves the other mode's reference for invalidation to release once.
    {
        RunLoopObj rl;
        RlObserver* o = make_observer(true);
        compat_cf_runloop_add_observer(&rl, o, mode_ptr(kDefaultMode));
        compat_cf_runloop_add_observer(&rl, o, mode_ptr(kOtherMode));
        compat_cf_runloop_remove_observer(&rl, o, mode_ptr(kDefaultMode));
        eq(static_cast<size_t>(machlator::objc::test_retain_count(o)), 2,
           "explicit removal releases only the removed mode's reference");
        compat_cf_runloop_observer_invalidate(o);
        eq(observer_count(rl, o), 0, "invalidation removes the mode left after explicit removal");
        eq(static_cast<size_t>(machlator::objc::test_retain_count(o)), 1,
           "explicit removal and invalidation balance their references");
        machlator::objc::release_object(o);
    }

    // Racing an add with invalidation has two valid orders, but both end with no list entry and only the creator reference.
    int race_failures = 0;
    for (int i = 0; i < 100; ++i) {
        RunLoopObj rl;
        RlObserver* o = make_observer(true);
        std::thread adding([&] { compat_cf_runloop_add_observer(&rl, o, mode_ptr(kDefaultMode)); });
        std::thread invalidating([&] { compat_cf_runloop_observer_invalidate(o); });
        adding.join();
        invalidating.join();
        if (observer_count(rl, o) != 0 || machlator::objc::test_retain_count(o) != 1) ++race_failures;
        machlator::objc::release_object(o);
    }
    eq(static_cast<size_t>(race_failures), 0, "racing add and invalidate never loses a run-loop reference");

    std::printf("runloop observer: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
