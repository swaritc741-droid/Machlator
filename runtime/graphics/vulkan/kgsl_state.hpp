#pragma once

// What the kernel's side of an Adreno (KGSL, /dev/kgsl-3d0) can say after a lost device, whichever driver runs: which of
// the driver's calls it refused and with what error, how many GPU faults it counted for a context, and how far that
// context had got. Vulkan passes on a bare DEVICE_LOST for all of it: Turnip returns it for every refused submission, and
// Assassin's Creed Shadows was lost three times on Qualcomm's drivers with an empty fault report and no command buffer
// unfinished (2026-12-23). UAPI: msm_kgsl.h. Only C headers: the hook library has no libc++.

#include <errno.h>
#include <stdint.h>
#include <sys/ioctl.h>

namespace machlator::gfx::vk::kgsl {

enum class Call { kOther, kSubmit, kMemory };

constexpr unsigned kIoctlType = 0x09;

// The kind of a call by its ioctl request (the number in bits 0-7, the driver's letter in 8-15; the sizes above them differ
// between kernels).
constexpr Call call_of(unsigned request) {
    if (((request >> 8) & 0xFFu) != kIoctlType) return Call::kOther;
    switch (request & 0xFFu) {
        case 0x10:  // RINGBUFFER_ISSUEIBCMDS
        case 0x3D:  // SUBMIT_COMMANDS
        case 0x4A:  // GPU_COMMAND
        case 0x55:  // GPU_SPARSE_COMMAND
        case 0x57:  // GPU_AUX_COMMAND
            return Call::kSubmit;
        case 0x15:  // MAP_USER_MEM
        case 0x2F:  // GPUMEM_ALLOC
        case 0x34:  // GPUMEM_ALLOC_ID
        case 0x45:  // GPUOBJ_ALLOC
        case 0x48:  // GPUOBJ_IMPORT
        case 0x50:  // SPARSE_PHYS_ALLOC
        case 0x52:  // SPARSE_VIRT_ALLOC
        case 0x54:  // SPARSE_BIND
        case 0x56:  // GPUMEM_BIND_RANGES
            return Call::kMemory;
        default:
            return Call::kOther;
    }
}

// Not a refusal: the driver repeats the call itself.
constexpr bool repeated(int err) { return err == EINTR || err == EAGAIN; }

// What a refused submission's error usually stands for in Qualcomm's kernel driver.
constexpr const char* submit_error_meaning(int err) {
    switch (err) {
        case EPROTO: return "a GPU fault in an earlier submission; the kernel skipped that one and went on";
        case EDEADLK: return "the kernel gave the context up after a GPU fault or a hang";
        case ENOENT: return "the context is gone";
        case ENOMEM: return "the kernel had no memory left for it";
        case EINVAL: return "the kernel did not accept its contents: a buffer it does not know, a size or a sync point";
        case ETIMEDOUT: return "the context's queue stayed full, the GPU did not get on";
        default: return "no usual meaning known";
    }
}

// How often calls of one kind were refused, the first and the last time.
struct Refusals {
    uint64_t count;
    int first_error, last_error;
    uint32_t first_call, last_call;  // ioctl number
};

// Any thread. The first refusal's fields are written once, by the thread that counted it.
inline void note_refusal(Refusals& r, unsigned request, int err) {
    if (__atomic_fetch_add(&r.count, 1, __ATOMIC_ACQ_REL) == 0) {
        __atomic_store_n(&r.first_call, request & 0xFFu, __ATOMIC_RELAXED);
        __atomic_store_n(&r.first_error, err, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&r.last_call, request & 0xFFu, __ATOMIC_RELAXED);
    __atomic_store_n(&r.last_error, err, __ATOMIC_RELEASE);
}
inline Refusals read_refusals(const Refusals& r) {
    Refusals out{};
    out.count = __atomic_load_n(&r.count, __ATOMIC_ACQUIRE);
    out.first_error = __atomic_load_n(&r.first_error, __ATOMIC_ACQUIRE);
    out.last_error = __atomic_load_n(&r.last_error, __ATOMIC_ACQUIRE);
    out.first_call = __atomic_load_n(&r.first_call, __ATOMIC_RELAXED);
    out.last_call = __atomic_load_n(&r.last_call, __ATOMIC_RELAXED);
    return out;
}

// ---- Questions about a context, answered to the file descriptor that made it -----------------------------------------

struct DeviceGetProperty {
    unsigned int type;
    void* value;
    size_t sizebytes;
};
struct ContextProperty {
    uint64_t data;
    uint32_t size;
    uint32_t type;
    uint32_t contextid;
};
struct ContextFaults {
    int32_t faults;      // since the context was made
    uint32_t timestamp;  // of the last submission that faulted
};
struct ReadTimestamp {
    unsigned int context_id;
    unsigned int type;
    unsigned int timestamp;
};
constexpr unsigned long kGetProperty = _IOWR(kIoctlType, 0x2, DeviceGetProperty);
constexpr unsigned long kReadTimestamp = _IOWR(kIoctlType, 0x16, ReadTimestamp);
constexpr unsigned int kPropContextProperty = 0x28;
constexpr uint32_t kContextPropFaults = 1;
constexpr unsigned int kStarted = 1, kFinished = 2, kQueued = 3;  // enum kgsl_timestamp_type
constexpr uint32_t kMaxContextId = 1024;  // the kernel numbers them from 1; its table holds a few hundred

static_assert(sizeof(ContextProperty) == 24 && sizeof(ContextFaults) == 8 && sizeof(ReadTimestamp) == 12);

// How many submissions lie between two of a context's timestamps (they wrap round).
constexpr int32_t behind(uint32_t newer, uint32_t older) { return static_cast<int32_t>(newer - older); }

// ---- A GPU fault the kernel got over ---------------------------------------------------------------------------------
// After a fault the kernel skips that submission and runs the next one, unless the context asked to end with its first
// fault (KGSL_CONTEXT_INVALIDATE_ON_FAULT) or faults too often; then it is invalid and takes no more submissions. Turnip
// asks for the reset status after every wait (kgsl_device_check_status) and calls the device lost after any fault of its
// own, also one the kernel got over: Assassin's Creed Shadows ended twice although the kernel had taken 47 and 10 more
// submissions of that context by then (2026-12-23).
// The kernel tells of one such fault in three ways, each once: by the reset status, by EPROTO from the next wait (which did
// end: what it waited for is done) and by EPROTO from the next submission (which was taken: it is in the context's queue,
// only its timestamp is not handed back). Turnip gives the device up on any of them. 0.5.90 kept the first from it alone,
// and the game ended with the same fault. (Read in Qualcomm's kernel driver, github.com/qualcomm-linux/kgsl.)

constexpr unsigned int kPropGpuResetStat = 0x9;  // in: the context's id, out: enum kgsl_ctx_reset_stat, then cleared
constexpr uint32_t kResetNone = 0, kResetInnocent = 2;
constexpr bool reset_is_ours(uint32_t stat) { return stat != kResetNone && stat != kResetInnocent; }

struct FaultReport {  // struct kgsl_fault_report
    uint64_t faultlist;
    uint32_t faultnents, faultsize, context_id, padding;
};
// Without a list only the question whether there is one: EINVAL while the context is valid.
constexpr unsigned long kGetFaultReport = _IOWR(kIoctlType, 0x5E, FaultReport);
static_assert(sizeof(FaultReport) == 24);

// Faults kept from the driver. Not without end: a game that faults in every picture is a slide show, not a game.
struct Survived {
    static constexpr int kBurst = 8;  // as many within kWindowNs, the next one is the driver's to see
    static constexpr int64_t kWindowNs = 10'000'000'000;
    uint64_t count;
    int64_t at[kBurst];    // ns, by count
    uint64_t key[kBurst];  // which fault it was (fault_key), 0: not known
    bool busy;
};
// Any thread. True = the driver is not told. A fault with a key counts once, however often the kernel tells of it.
inline bool survive_fault(Survived& s, int64_t now_ns, uint64_t key = 0) {
    while (__atomic_test_and_set(&s.busy, __ATOMIC_ACQUIRE)) {
    }
    bool ok = false;
    for (int i = 0; key && i < Survived::kBurst; ++i) ok = ok || s.key[i] == key;
    if (!ok) {
        const uint64_t i = s.count % Survived::kBurst;
        ok = s.count < Survived::kBurst || now_ns - s.at[i] >= Survived::kWindowNs;
        if (ok) {
            s.at[i] = now_ns;
            s.key[i] = key;
            __atomic_store_n(&s.count, s.count + 1, __ATOMIC_RELEASE);
        }
    }
    __atomic_clear(&s.busy, __ATOMIC_RELEASE);
    return ok;
}

struct WaitTimestamp {  // struct kgsl_device_waittimestamp_ctxtid
    unsigned int context_id, timestamp, timeout;
};
struct GpuCommand {  // struct kgsl_gpu_command
    uint64_t flags, cmdlist;
    uint32_t cmdsize, numcmds;
    uint64_t objlist;
    uint32_t objsize, numobjs;
    uint64_t synclist;
    uint32_t syncsize, numsyncs, context_id, timestamp;
};
struct GpuAuxCommand {  // struct kgsl_gpu_aux_command: here a sparse bind
    uint64_t flags, cmdlist;
    uint32_t cmdsize, numcmds;
    uint64_t synclist;
    uint32_t syncsize, numsyncs, context_id, timestamp;
};
static_assert(sizeof(WaitTimestamp) == 12 && sizeof(GpuCommand) == 64 && sizeof(GpuAuxCommand) == 48);
constexpr unsigned long kWaitTimestamp = _IOW(kIoctlType, 0x7, WaitTimestamp);
constexpr unsigned long kGpuCommand = _IOWR(kIoctlType, 0x4A, GpuCommand);
constexpr unsigned long kGpuAuxCommand = _IOWR(kIoctlType, 0x57, GpuAuxCommand);

// The context a wait or a submission is for (0: another call, or a kernel whose struct has another size), and where the
// driver expects a submission's timestamp.
struct CallContext {
    uint32_t id;
    uint32_t* timestamp;
};
inline CallContext call_context(unsigned long request, void* arg) {
    if (!arg) return {0, nullptr};
    switch (static_cast<uint32_t>(request)) {
        case static_cast<uint32_t>(kWaitTimestamp): return {static_cast<WaitTimestamp*>(arg)->context_id, nullptr};
        case static_cast<uint32_t>(kGpuCommand): {
            auto* c = static_cast<GpuCommand*>(arg);
            return {c->context_id, &c->timestamp};
        }
        case static_cast<uint32_t>(kGpuAuxCommand): {
            auto* c = static_cast<GpuAuxCommand*>(arg);
            return {c->context_id, &c->timestamp};
        }
        default: return {0, nullptr};
    }
}

// `kernel`: int (int fd, unsigned long request, void* arg), as ioctl.
template <class Kernel>
int ask(Kernel&& kernel, int fd, unsigned long request, void* arg) {
    int r;
    do {
        r = kernel(fd, request, arg);
    } while (r != 0 && repeated(errno));
    return r;
}

// The kernel still runs the context. Not known (a kernel without the report): no. Only for contexts made with fault info.
template <class Kernel>
bool context_valid(Kernel&& kernel, int fd, uint32_t id) {
    FaultReport rep{0, 0, 0, id, 0};
    return ask(kernel, fd, kGetFaultReport, &rep) != 0 && errno == EINVAL;
}

// The context's last fault: its id and how many it has had. 0: the kernel does not say.
template <class Kernel>
uint64_t fault_key(Kernel&& kernel, int fd, uint32_t id) {
    ContextFaults f{};
    ContextProperty p{reinterpret_cast<uintptr_t>(&f), sizeof(f), kContextPropFaults, id};
    DeviceGetProperty q{kPropContextProperty, &p, sizeof(p)};
    if (ask(kernel, fd, kGetProperty, &q) != 0 || f.faults <= 0) return 0;
    return static_cast<uint64_t>(id) << 32 | static_cast<uint32_t>(f.faults);
}

// The reset status `stat` of context `id`, as the kernel just gave it (and cleared it): true = the driver gets kResetNone.
template <class Kernel>
bool survive_reset(Kernel&& kernel, Survived& s, int64_t now_ns, int fd, uint32_t id, uint32_t stat) {
    return reset_is_ours(stat) && context_valid(kernel, fd, id) && survive_fault(s, now_ns, fault_key(kernel, fd, id));
}

// A wait or a submission of a context made by the driver ended with EPROTO: true = it is to end with 0, and `arg` is as after
// a call that went well.
template <class Kernel>
bool survive_call(Kernel&& kernel, Survived& s, int64_t now_ns, int fd, unsigned long request, void* arg) {
    const CallContext c = call_context(request, arg);
    if (!c.id || !context_valid(kernel, fd, c.id)) return false;
    ReadTimestamp queued{c.id, kQueued, 0};  // the driver submits to one context from one thread at a time: it is this one's
    if (c.timestamp && ask(kernel, fd, kReadTimestamp, &queued) != 0) return false;
    if (!survive_fault(s, now_ns, fault_key(kernel, fd, c.id))) return false;
    if (c.timestamp) *c.timestamp = queued.timestamp;
    return true;
}

// ---- A poll that waited for the GPU --------------------------------------------------------------------------------------
// Turnip asks "is this timestamp done?" with a wait of 0 ms, and the kernel takes 0 for no limit at all
// (adreno_drawctxt_wait: "if (timeout == 0) timeout = UINT_MAX"). So on every Turnip from before Mesa e984ef29 (MR 44838,
// 2026-10-08) vkGetFenceStatus and vkGetSemaphoreCounterValue return only when the GPU is done, and so does each
// vkQueueSubmit that signals a timeline semaphore: Mesa emulates those on KGSL and polls the pending ones there
// (vk_sync_timeline_gc_locked). Zink submits like that. The question is answered as the newer driver does it, from the
// context's finished timestamp. Turnip's waits without a limit carry 0xFFFFFFFF, not 0.
enum class Poll { kNotAPoll, kDone, kPending };  // kNotAPoll: also when the kernel does not say; the wait is made as it is
template <class Kernel>
Poll poll_of(Kernel&& kernel, int fd, unsigned long request, const void* arg) {
    if (static_cast<uint32_t>(request) != static_cast<uint32_t>(kWaitTimestamp) || !arg) return Poll::kNotAPoll;
    const auto* w = static_cast<const WaitTimestamp*>(arg);
    if (w->timeout != 0) return Poll::kNotAPoll;
    ReadTimestamp done{w->context_id, kFinished, 0};
    if (ask(kernel, fd, kReadTimestamp, &done) != 0) return Poll::kNotAPoll;
    return behind(done.timestamp, w->timestamp) >= 0 ? Poll::kDone : Poll::kPending;
}

}  // namespace machlator::gfx::vk::kgsl
