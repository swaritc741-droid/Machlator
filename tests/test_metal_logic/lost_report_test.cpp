// The report of a lost GPU: kgsl_state.hpp (which kernel calls were refused, and what that means) and
// metal_runtime_submit_note.hpp (what a submission held besides shaders).
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "graphics/metal/metal_runtime_submit_note.hpp"
#include "graphics/vulkan/kgsl_state.hpp"

namespace kgsl = machlator::gfx::vk::kgsl;
namespace note = machlator::gfx::metal::submit_note;

static int g_ok = 0, g_fail = 0;
static void check(bool ok, const char* what) {
    ok ? ++g_ok : ++g_fail;
    if (!ok) std::printf("FAIL: %s\n", what);
}
static void same(const std::string& got, const std::string& want, const char* what) {
    check(got == want, what);
    if (got != want) std::printf("  got  \"%s\"\n  want \"%s\"\n", got.c_str(), want.c_str());
}

struct GpuCommand {  // struct kgsl_gpu_command, only its size matters here
    uint64_t f[14];
};

// The kernel's side of one context, as far as a fault is concerned (qualcomm-linux/kgsl): each of its three ways to tell of a
// fault says so once, a submission is queued before it is refused, and the struct comes back only when the call went well.
struct FakeKernel {
    uint32_t id = 7, queued = 100, retired = 100, reset = kgsl::kResetNone;
    int faults = 0;
    bool wait_tells = false, submit_tells = false, valid = true, counts_faults = true, reads_queued = true;
    int interrupted = 0;  // so many calls end with EINTR first
    int calls = 0;

    void fault() {
        ++faults;
        wait_tells = submit_tells = true;
        reset = 1;
    }
    int fail(int e) {
        errno = e;
        return -1;
    }
    int operator()(int fd, unsigned long request, void* arg) {
        ++calls;
        if (fd != 3) return fail(EBADF);
        if (interrupted > 0) return --interrupted, fail(EINTR);
        if (request == kgsl::kGetFaultReport) {
            auto* r = static_cast<kgsl::FaultReport*>(arg);
            return r->context_id != id || valid ? fail(EINVAL) : 0;
        }
        if (request == kgsl::kGetProperty) {
            auto* p = static_cast<kgsl::DeviceGetProperty*>(arg);
            if (p->type == kgsl::kPropGpuResetStat) {
                *static_cast<uint32_t*>(p->value) = std::exchange(reset, kgsl::kResetNone);
                return 0;
            }
            auto* c = static_cast<kgsl::ContextProperty*>(p->value);
            if (p->type != kgsl::kPropContextProperty || !counts_faults || c->contextid != id || c->type != kgsl::kContextPropFaults ||
                c->size != sizeof(kgsl::ContextFaults)) {
                return fail(EINVAL);
            }
            *reinterpret_cast<kgsl::ContextFaults*>(static_cast<uintptr_t>(c->data)) = {faults, queued};
            return 0;
        }
        if (request == kgsl::kReadTimestamp) {
            auto* t = static_cast<kgsl::ReadTimestamp*>(arg);
            if (!reads_queued || t->context_id != id || (t->type != kgsl::kQueued && t->type != kgsl::kFinished)) return fail(EINVAL);
            t->timestamp = t->type == kgsl::kQueued ? queued : retired;
            return 0;
        }
        if (request == kgsl::kWaitTimestamp) {
            if (!valid) return fail(EDEADLK);
            retired = queued;
            return std::exchange(wait_tells, false) ? fail(EPROTO) : 0;
        }
        uint32_t* ts = request == kgsl::kGpuCommand      ? &static_cast<kgsl::GpuCommand*>(arg)->timestamp
                       : request == kgsl::kGpuAuxCommand ? &static_cast<kgsl::GpuAuxCommand*>(arg)->timestamp
                                                         : nullptr;
        if (!ts) return fail(ENOTTY);
        if (!valid) return fail(EDEADLK);
        ++queued;
        if (std::exchange(submit_tells, false)) return fail(EPROTO);
        *ts = queued;
        return 0;
    }
};

// What the hook does with the driver's calls, and a driver that gives up on what Turnip gives up on.
struct FakeDriver {
    FakeKernel k;
    kgsl::Survived s{};
    int64_t now = 1'000'000'000;
    bool go_on = true, lost = false;

    int call(unsigned long request, void* arg) {
        const int r = kgsl::ask(k, 3, request, arg);
        if (r == 0 || errno != EPROTO || !go_on) return r;
        return kgsl::survive_call(k, s, now, 3, request, arg) ? 0 : (errno = EPROTO, -1);
    }
    uint32_t submit() {
        kgsl::GpuCommand c{};
        c.context_id = k.id;
        if (call(kgsl::kGpuCommand, &c) != 0) lost = true;
        return c.timestamp;
    }
    uint32_t bind() {
        kgsl::GpuAuxCommand c{};
        c.context_id = k.id;
        if (call(kgsl::kGpuAuxCommand, &c) != 0) lost = true;
        return c.timestamp;
    }
    void wait(uint32_t timestamp) {
        kgsl::WaitTimestamp w{k.id, timestamp, 1000};
        if (call(kgsl::kWaitTimestamp, &w) != 0) lost = true;
    }
    void check_status() {
        uint32_t stat = k.id;
        kgsl::DeviceGetProperty p{kgsl::kPropGpuResetStat, &stat, sizeof(stat)};
        kgsl::ask(k, 3, kgsl::kGetProperty, &p);
        if (go_on && kgsl::survive_reset(k, s, now, 3, k.id, stat)) stat = kgsl::kResetNone;
        if (kgsl::reset_is_ours(stat)) lost = true;
    }
};

static void test_survived_calls() {
    using D = FakeDriver;
    // Every order in which the three ways can come.
    const std::vector<std::vector<int>> orders = {{0, 1, 2, 3}, {3, 2, 1, 0}, {1, 3, 0, 2}, {2, 0, 3, 1}};
    for (const std::vector<int>& order : orders) {
        D d;
        for (int fault = 1; fault <= 3; ++fault) {
            d.k.fault();
            for (int step : order) {
                if (step == 0) d.wait(d.k.queued);
                if (step == 1) d.check_status();
                if (step == 2) check(d.submit() == d.k.queued, "the driver gets the timestamp the submission has");
                if (step == 3) check(d.bind() == d.k.queued, "and so does a sparse bind");
            }
            d.now += 1'000'000'000;
            check(!d.lost, "a fault the kernel got over does not end the game");
            check(d.s.count == static_cast<uint64_t>(fault), "and counts once, however it was told");
        }
    }
    {
        D d;  // without the protection: what 0.5.90 ended with
        d.go_on = false;
        d.k.fault();
        d.submit();
        check(d.lost, "switched off, the driver hears of it");
    }
    {
        D d;
        d.k.fault();
        d.k.valid = false;
        d.wait(100);
        check(d.lost && d.s.count == 0, "a context the kernel gave up stays lost");
        d.lost = false;
        d.submit();
        check(d.lost && d.s.count == 0, "also at the next submission");
    }
    {
        D d;  // EPROTO, but the context became invalid just then
        d.k.fault();
        kgsl::GpuCommand c{};
        c.context_id = d.k.id;
        check(d.k(3, kgsl::kGpuCommand, &c) != 0 && errno == EPROTO, "refused");
        d.k.valid = false;
        check(!kgsl::survive_call(d.k, d.s, d.now, 3, kgsl::kGpuCommand, &c), "not survived");
    }
    {
        D d;
        d.k.reads_queued = false;
        d.k.fault();
        d.submit();
        check(d.lost && d.s.count == 0, "without the timestamp the driver must not go on: it would wait for the wrong one");
    }
    {
        D d;  // a kernel that does not count: every telling is taken for a fault of its own
        d.k.counts_faults = false;
        for (int i = 0; i < 2; ++i) {
            d.k.fault();
            d.wait(d.k.queued);
            d.submit();
            d.check_status();
        }
        check(!d.lost && d.s.count == 6, "still survived, only the limit comes sooner");
    }
    {
        D d;
        d.k.fault();
        d.k.interrupted = 2;
        d.wait(d.k.queued);
        d.k.fault();
        kgsl::GpuCommand c{};
        c.context_id = d.k.id;
        check(d.k(3, kgsl::kGpuCommand, &c) != 0, "refused");
        d.k.interrupted = 3;
        check(kgsl::survive_call(d.k, d.s, d.now, 3, kgsl::kGpuCommand, &c) && c.timestamp == d.k.queued,
              "interrupted questions are asked again");
    }
    {
        D d;  // not without end
        int n = 0;
        while (!d.lost && n < 100) {
            d.k.fault();
            d.submit();
            d.now += 100'000'000;
            ++n;
        }
        check(n == kgsl::Survived::kBurst + 1, "the ninth fault within 10 s is the driver's");
    }
    {
        FakeKernel k;
        kgsl::Survived s{};
        k.fault();
        kgsl::ReadTimestamp other{k.id, kgsl::kQueued, 0};
        const int before = k.calls;
        check(!kgsl::survive_call(k, s, 1, 3, kgsl::kReadTimestamp, &other) && k.calls == before, "another call is left alone");
        check(!kgsl::survive_call(k, s, 1, 3, kgsl::kGpuCommand, nullptr) && k.calls == before, "and one without an argument");
        check(kgsl::call_context(_IOWR(0x09, 0x4A, uint64_t[9]), &other).id == 0, "a struct of another size is not read");
    }
}

// A wait of 0 ms is a question, and the kernel is not made to wait for the answer.
static void test_polls() {
    using kgsl::Poll;
    FakeKernel k;
    k.queued = 105;
    const auto poll = [&k](uint32_t timestamp, uint32_t timeout, uint32_t id = 7) {
        kgsl::WaitTimestamp w{id, timestamp, timeout};
        return kgsl::poll_of(k, 3, kgsl::kWaitTimestamp, &w);
    };
    check(poll(99, 0) == Poll::kDone && poll(100, 0) == Poll::kDone, "what is finished is done");
    check(poll(101, 0) == Poll::kPending && poll(105, 0) == Poll::kPending, "what is not is pending");
    check(k.retired == 100, "and nobody waited for it");
    k.interrupted = 2;
    check(poll(101, 0) == Poll::kPending, "an interrupted question is asked again");
    const int before = k.calls;
    check(poll(101, 1) == Poll::kNotAPoll && poll(101, 0xFFFFFFFFu) == Poll::kNotAPoll, "real waits stay the kernel's");
    kgsl::ReadTimestamp other{};
    check(kgsl::poll_of(k, 3, kgsl::kReadTimestamp, &other) == Poll::kNotAPoll &&
              kgsl::poll_of(k, 3, kgsl::kWaitTimestamp, nullptr) == Poll::kNotAPoll && k.calls == before,
          "and so do other calls, without a question");
    check(poll(101, 0, 8) == Poll::kNotAPoll, "a context the kernel does not know: the wait itself tells the error");
    k.retired = 3;
    check(poll(0xFFFFFFFEu, 0) == Poll::kDone && poll(4, 0) == Poll::kPending, "also over the wrap");
}

int main() {
    using kgsl::Call;
    // ---- which calls count
    check(kgsl::call_of(_IOWR(0x09, 0x4A, GpuCommand)) == Call::kSubmit, "GPU_COMMAND is a submission");
    check(kgsl::call_of(_IOWR(0x09, 0x4A, uint64_t)) == Call::kSubmit, "whatever the size of its struct");
    check(kgsl::call_of(_IOWR(0x09, 0x57, GpuCommand)) == Call::kSubmit, "GPU_AUX_COMMAND too");
    check(kgsl::call_of(_IOWR(0x09, 0x45, uint64_t)) == Call::kMemory, "GPUOBJ_ALLOC asks for memory");
    check(kgsl::call_of(_IOWR(0x09, 0x56, uint64_t)) == Call::kMemory, "and so does GPUMEM_BIND_RANGES");
    check(kgsl::call_of(kgsl::kGetProperty) == Call::kOther, "a property the kernel does not know is no refusal");
    check(kgsl::call_of(_IOW(0x09, 0x7, uint64_t)) == Call::kOther, "nor is a wait that ran out");
    check(kgsl::call_of(_IOWR(0x0A, 0x4A, GpuCommand)) == Call::kOther, "another driver's call of the same number");
    check(kgsl::repeated(EINTR) && kgsl::repeated(EAGAIN) && !kgsl::repeated(ENOMEM), "interrupted calls are repeated");

    // ---- the first and the last refusal
    kgsl::Refusals r{};
    check(kgsl::read_refusals(r).count == 0, "none at first");
    kgsl::note_refusal(r, _IOWR(0x09, 0x57, uint64_t), EPROTO);
    kgsl::note_refusal(r, _IOWR(0x09, 0x4A, GpuCommand), EDEADLK);
    const kgsl::Refusals got = kgsl::read_refusals(r);
    check(got.count == 2 && got.first_error == EPROTO && got.first_call == 0x57 && got.last_error == EDEADLK && got.last_call == 0x4A,
          "the first one stays, the last one follows");
    check(std::strcmp(kgsl::submit_error_meaning(EPROTO), kgsl::submit_error_meaning(ENOMEM)) != 0 &&
              std::strstr(kgsl::submit_error_meaning(12345), "no usual meaning"),
          "each known error has its own meaning");
    {
        kgsl::Refusals many{};
        std::vector<std::thread> t;
        for (int k = 0; k < 4; ++k) {
            t.emplace_back([&many] {
                for (int i = 0; i < 1000; ++i) kgsl::note_refusal(many, _IOWR(0x09, 0x4A, uint64_t), ENOMEM);
            });
        }
        for (auto& x : t) x.join();
        const kgsl::Refusals m = kgsl::read_refusals(many);
        check(m.count == 4000 && m.first_error == ENOMEM && m.last_call == 0x4A, "from several threads at once");
    }
    // Faults the kernel got over: kept from the driver, but not without end.
    check(!kgsl::reset_is_ours(0) && kgsl::reset_is_ours(1) && !kgsl::reset_is_ours(2) && kgsl::reset_is_ours(3),
          "guilty and unknown resets are this context's, innocent ones are not");
    {
        constexpr int64_t kSec = 1'000'000'000;
        kgsl::Survived f{};
        int64_t t = 5 * kSec;
        for (int i = 0; i < kgsl::Survived::kBurst; ++i, t += kSec) check(kgsl::survive_fault(f, t), "a burst goes unheard");
        check(!kgsl::survive_fault(f, t) && f.count == kgsl::Survived::kBurst, "the next one within 10 s does not");
        check(kgsl::survive_fault(f, 15 * kSec), "10 s after the first of them another one may");
        check(!kgsl::survive_fault(f, 15 * kSec + 1), "but only one: the second of them is 9 s old");
        for (int i = 0; i < 100; ++i) check(kgsl::survive_fault(f, (100 + 2 * i) * kSec), "one in 2 s goes on for ever");
        kgsl::Survived many{};
        std::atomic<int> taken{0};
        std::vector<std::thread> ts;
        for (int t2 = 0; t2 < 4; ++t2) {
            ts.emplace_back([&] {
                for (int i = 0; i < 1000; ++i) taken += kgsl::survive_fault(many, kSec) ? 1 : 0;
            });
        }
        for (std::thread& x : ts) x.join();
        check(taken == kgsl::Survived::kBurst && many.count == kgsl::Survived::kBurst, "counted once from any thread");
    }
    test_survived_calls();
    test_polls();
    check(kgsl::behind(1240, 1234) == 6 && kgsl::behind(3, 0xFFFFFFFEu) == 5, "distance of timestamps, also over the wrap");

    // ---- what a command buffer held
    note::WorkNote w;
    same(note::work_text(w), "", "nothing besides shaders");
    w.passes = 2;
    w.buffer_copies.buffer(3 * 1024 * 1024);
    w.buffer_copies.buffer(512 * 1024);
    w.fills.buffer(4096);
    w.uploads.picture(256, 256);
    w.uploads.picture(2048, 1024);
    w.uploads.picture(1024, 1024);
    w.mipmaps.picture(512, 512);
    same(note::work_text(w),
         "2 render passes, 2 buffer copies (3.5 MiB), 1 buffer fills (4.0 KiB), 3 texture uploads (largest 2048x1024), "
         "1 mipmap chains (largest 512x512)",
         "each kind with its number and size");

    // ---- what a batch of new resources held
    note::InitBatchNote b;
    same(note::batch_text(b), "nothing", "an empty batch");
    b.new_images = 5;
    b.cleared = 1;
    b.uploads.picture(4096, 4096);
    b.converted = 1;
    b.staging_bytes = 16 * 1024 * 1024;
    b.zeroed.buffer(64ull * 1024 * 1024);
    b.zeroed.buffer(5ull * 1024 * 1024 * 1024);
    same(note::batch_text(b),
         "5 new textures (1 cleared), 1 texture uploads (largest 4096x4096), 1 unpacked by a shader, 16.0 MiB of upload buffers, "
         "2 memory ranges zeroed (5184.0 MiB)",
         "textures, uploads and zeroed memory");

    std::printf("%d checks, %d failed\n", g_ok + g_fail, g_fail);
    return g_fail != 0;
}
