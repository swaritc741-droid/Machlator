// The PC's OpenGL for the bench under qemu: a program of the PC that loads EGL, then qemu-aarch64 into its own process, and
// starts it. The emulated program and the OpenGL so share one address space (qemu maps a 64-bit program's memory as it is),
// and a pointer of a game is the same pointer here: a call needs no copying and no sizes.
//
//     host_gl <qemu-aarch64> <runtime_bench> <game> [arguments]        EGL_LIB=<path> another EGL than the system's
//
// The bench (bench_gl.cpp) finds the address of `Desk` in BENCH_HOST_GL. Each of its threads has a slot there and a thread of
// this side that runs its calls one after the other, so a context is current on one thread as on the phone.
#include <dlfcn.h>
#include <elf.h>
#include <execinfo.h>
#include <malloc.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "host_gl.hpp"

namespace {
Desk g_desk;
void* g_egl;
void* (*g_get)(const char*);

void wait_while(std::atomic<uint32_t>& word, uint32_t value)
{
    while (word.load(std::memory_order_acquire) == value) syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, value, nullptr, nullptr, 0);
}
void set(std::atomic<uint32_t>& word, uint32_t value)
{
    word.store(value, std::memory_order_release);
    syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}
void on_message(uint32_t source, uint32_t type, uint32_t, uint32_t, int32_t length, const char* text, const void*)
{
    static std::atomic<int> s_n{0};
    if (type == 0x824C && s_n++ < 200) std::fprintf(stderr, "[HOST_GL] %s: %.*s\n", source == 0x8248 ? "shader compiler" : "error", length > 900 ? 900 : length, text);
}
template <typename F> F* gl(const char* name) { return reinterpret_cast<F*>(g_get(name)); }

// Framebuffer 0 of the context that is current, as a .ppm; what the game had bound stays bound.
void picture(const char* path)
{
    static const auto get = gl<void(uint32_t, int32_t*)>("glGetIntegerv");
    static const auto bind = gl<void(uint32_t, uint32_t)>("glBindFramebuffer");
    static const auto bind_buffer = gl<void(uint32_t, uint32_t)>("glBindBuffer");
    static const auto read = gl<void(int, int, int, int, uint32_t, uint32_t, void*)>("glReadPixels");
    static const auto store = gl<void(uint32_t, int32_t)>("glPixelStorei");
    static const auto surface = reinterpret_cast<void* (*)(int32_t)>(dlsym(g_egl, "eglGetCurrentSurface"));
    static const auto display = reinterpret_cast<void* (*)()>(dlsym(g_egl, "eglGetCurrentDisplay"));
    static const auto query = reinterpret_cast<uint32_t (*)(void*, void*, int32_t, int32_t*)>(dlsym(g_egl, "eglQuerySurface"));
    int32_t w = 0, h = 0, fb = 0, pack = 0, row = 0;
    void* const s = surface(0x3059);
    if (!s || !query(display(), s, 0x3057, &w) || !query(display(), s, 0x3056, &h)) return;
    get(0x8CAA, &fb), get(0x88ED, &pack), get(0x0D02, &row);
    std::vector<uint8_t> data(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    bind(0x8CA8, 0), bind_buffer(0x88EB, 0), store(0x0D02, 0);
    read(0, 0, w, h, 0x1908, 0x1401, data.data());
    bind(0x8CA8, static_cast<uint32_t>(fb)), bind_buffer(0x88EB, static_cast<uint32_t>(pack)), store(0x0D02, row);
    std::FILE* const f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%d %d\n255\n", w, h);
    std::vector<uint8_t> line(static_cast<size_t>(w) * 3);
    for (int y = h - 1; y >= 0; --y) {
        for (int x = 0; x < w; ++x) std::memcpy(&line[static_cast<size_t>(x) * 3], &data[static_cast<size_t>(y * w + x) * 4], 3);
        std::fwrite(line.data(), 1, line.size(), f);
    }
    std::fclose(f);
}

// A fault on a thread of this side says where it was; one on a thread of qemu's is qemu's own business.
struct Action { void (*handler)(int, siginfo_t*, void*); unsigned long flags; void (*restorer)(); unsigned long mask; };
Action g_qemu[2];
std::atomic<int> g_ours[512];
__attribute__((no_stack_protector)) void on_fault(int sig, siginfo_t* info, void* context)
{
    const int me = static_cast<int>(syscall(SYS_gettid));
    bool ours = false;
    for (const auto& id : g_ours) ours |= id.load(std::memory_order_relaxed) == me;
    const auto* const r = static_cast<ucontext_t*>(context)->uc_mcontext.gregs;
    Dl_info at{};  // or a thread the driver made: in one of its libraries
    if (std::getenv("HOST_GL_FAULTS")) {
        char name[32] = {}, text[160];
        pthread_getname_np(pthread_self(), name, sizeof(name));
        const int n = std::snprintf(text, sizeof(text), "[HOST_GL] signal %d at %p, code at %llx, thread %d '%s'\n", sig, info->si_addr, r[REG_RIP], me, name);
        if (write(2, text, static_cast<size_t>(n)) < 0) _exit(1);
    }
    if (!ours && !dladdr(reinterpret_cast<void*>(r[REG_RIP]), &at)) return g_qemu[sig == SIGBUS].handler(sig, info, context);
    std::fprintf(stderr, "[HOST_GL] signal %d code %d at %p, %s, on thread %d\n", sig, info->si_code, info->si_addr, r[REG_ERR] & 2 ? "a write" : "a read", me);
    void* list[48];
    const int n = backtrace(list, 48);
    for (int i = 0; i < n; ++i) {
        Dl_info d{};
        dladdr(list[i], &d);
        std::fprintf(stderr, "[HOST_GL]   %s + 0x%lx %s\n", d.dli_fname ? d.dli_fname : "?", static_cast<char*>(list[i]) - static_cast<char*>(d.dli_fbase), d.dli_sname ? d.dli_sname : "");
    }
    for (Slot& s : g_desk.slots) if (s.state.load() == kAsked) std::fprintf(stderr, "[HOST_GL]   a call that is not done: %s of %p (%lx, %lx, %lx, %lx, %lx, %lx)\n", s.notation, s.function, s.whole[0], s.whole[1], s.whole[2], s.whole[3], s.whole[4], s.whole[5]);
    _exit(139);
}
// Once qemu has its handlers: the first call of the emulated program comes after that.
void watch_faults()
{
    static std::atomic<bool> s_done{false};
    if (s_done.exchange(true)) return;
    for (const int sig : {SIGSEGV, SIGBUS}) {
        Action now;
        syscall(SYS_rt_sigaction, sig, nullptr, &now, 8);
        g_qemu[sig == SIGBUS] = now;
        now.handler = &on_fault;
        syscall(SYS_rt_sigaction, sig, &now, nullptr, 8);
    }
}
void one_of_ours()
{
    static std::atomic<uint32_t> s_n{0};
    const uint32_t n = s_n++;
    if (n < std::size(g_ours)) g_ours[n] = static_cast<int>(syscall(SYS_gettid));
    sigset_t faults;
    sigemptyset(&faults), sigaddset(&faults, SIGSEGV), sigaddset(&faults, SIGBUS);
    pthread_sigmask(SIG_UNBLOCK, &faults, nullptr);
}

// The call as the processor of the PC wants it: whole numbers and pointers in their order (six in registers), floating point
// numbers in theirs. The bench hands them over as arm64 passes them: eight registers of each kind, then the stack.
uint64_t call(const Slot& s)
{
    uint64_t whole[24] = {};
    double real[8] = {};
    int wholes = 0, reals = 0, arm_whole = 0, arm_real = 0, arm_stack = 0;
    const char* p = std::strchr(s.notation, '(');
    for (p = p ? p + 1 : ""; *p && *p != ')'; ++p) {
        if (*p == 'f' || *p == 'd') {
            const uint64_t v = arm_real < 8 ? s.real[arm_real++] : s.stack[arm_stack++];
            if (reals < 8) std::memcpy(&real[reals++], &v, 8);
        } else {
            uint64_t v = arm_whole < 8 ? s.whole[arm_whole++] : s.stack[arm_stack++];
            if (*p == 'u') v = static_cast<uint32_t>(v);
            if (*p == 'i') v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v)));
            if (*p == 'B') v = static_cast<uint8_t>(v);
            if (*p == 'b') v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(v)));
            if (*p == 'H') v = static_cast<uint16_t>(v);
            if (*p == 'h') v = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(v)));
            if (wholes < 24) whole[wholes++] = v;
        }
    }
    const uint64_t* const w = whole;
    using F = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, double, double, double, double, double, double, double, double,
                           uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    return reinterpret_cast<F>(s.function)(w[0], w[1], w[2], w[3], w[4], w[5], real[0], real[1], real[2], real[3], real[4], real[5], real[6], real[7],
                                           w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
}
void* serve(void* p)
{
    Slot& s = *static_cast<Slot*>(p);
    one_of_ours();
    for (;;) {
        wait_while(s.state, kIdle);
        watch_faults();
        switch (s.what) {
        case kCall: s.result = call(s); break;
        case kFind: s.result = reinterpret_cast<uint64_t>(!std::strncmp(s.notation, "egl", 3) ? dlsym(g_egl, s.notation) : g_get(s.notation)); break;
        case kListen: gl<void(void (*)(uint32_t, uint32_t, uint32_t, uint32_t, int32_t, const char*, const void*), const void*)>("glDebugMessageCallback")(&on_message, nullptr); break;
        case kPicture: picture(s.notation); break;
        case kLeave: {
            const auto make = reinterpret_cast<uint32_t (*)(void*, void*, void*, void*)>(dlsym(g_egl, "eglMakeCurrent"));
            const auto display = reinterpret_cast<void* (*)()>(dlsym(g_egl, "eglGetCurrentDisplay"));
            if (void* d = display()) make(d, nullptr, nullptr, nullptr);
            reinterpret_cast<uint32_t (*)()>(dlsym(g_egl, "eglReleaseThread"))();
        }
        }
        set(s.state, kIdle);
    }
}
// Off the first thread: the heap of the process's break stays qemu's (it has a libc of its own, linked in).
void* prepare(void*)
{
    const char* const lib = std::getenv("EGL_LIB");
    g_egl = dlopen(lib ? lib : "libEGL.so.1", RTLD_NOW);
    if (!g_egl) return std::fprintf(stderr, "[HOST_GL] %s\n", dlerror()), nullptr;
    g_get = reinterpret_cast<void* (*)(const char*)>(dlsym(g_egl, "eglGetProcAddress"));
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 8 << 20);
    for (Slot& s : g_desk.slots) {
        pthread_t t;
        pthread_create(&t, &a, serve, &s);
    }
    return &g_desk;
}

struct Loaded { uint64_t entry, headers; uint16_t count; };
Loaded load(const char* path)
{
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    Elf64_Ehdr e;
    if (fd < 0 || read(fd, &e, sizeof(e)) != sizeof(e) || e.e_type != ET_DYN) std::fprintf(stderr, "[HOST_GL] %s is not what is wanted\n", path), std::exit(1);
    std::vector<Elf64_Phdr> ph(e.e_phnum);
    if (pread(fd, ph.data(), ph.size() * sizeof(ph[0]), static_cast<off_t>(e.e_phoff)) < 0) std::exit(1);
    uint64_t top = 0;
    for (const auto& h : ph) if (h.p_type == PT_LOAD && h.p_vaddr + h.p_memsz > top) top = h.p_vaddr + h.p_memsz;
    const uint64_t page = 4096;
    auto* const base = static_cast<uint8_t*>(mmap(nullptr, top + page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    for (const auto& h : ph) {
        if (h.p_type != PT_LOAD) continue;
        const int prot = (h.p_flags & PF_R ? PROT_READ : 0) | (h.p_flags & PF_W ? PROT_WRITE : 0) | (h.p_flags & PF_X ? PROT_EXEC : 0);
        const uint64_t from = h.p_vaddr & ~(page - 1), lead = h.p_vaddr - from, file_end = h.p_vaddr + h.p_filesz, end = (h.p_vaddr + h.p_memsz + page - 1) & ~(page - 1);
        const uint64_t file_pages = (file_end + page - 1) & ~(page - 1);
        if (h.p_filesz) mmap(base + from, h.p_filesz + lead, prot, MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(h.p_offset - lead));
        if (end > file_pages) mmap(base + file_pages, end - file_pages, prot, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0);
        if (h.p_memsz > h.p_filesz && (h.p_flags & PF_W)) std::memset(base + file_end, 0, file_pages - file_end);
    }
    close(fd);
    uint64_t headers = 0;
    for (const auto& h : ph) if (h.p_type == PT_LOAD && h.p_offset <= e.e_phoff && e.e_phoff < h.p_offset + h.p_filesz) headers = reinterpret_cast<uint64_t>(base) + h.p_vaddr + e.e_phoff - h.p_offset;
    return {reinterpret_cast<uint64_t>(base) + e.e_entry, headers, e.e_phnum};
}
}  // namespace

int main(int argc, char** argv, char** envp)
{
    if (argc < 3) return std::puts("host_gl <qemu-aarch64> <program> [arguments]"), 2;
    // The process's break is qemu's alone (each libc remembers where it ended last): every thread here gets an arena of its own.
    mallopt(M_ARENA_MAX, 100000);
    mallopt(M_TRIM_THRESHOLD, -1);  // and what the first one has is never given back
    // A signal of the emulated program is for its own threads.
    sigset_t all, before;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    pthread_t t;
    void* ready = nullptr;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 8 << 20);
    pthread_create(&t, &a, prepare, nullptr);
    pthread_join(t, &ready);
    pthread_sigmask(SIG_SETMASK, &before, nullptr);
    if (!ready) return 1;
    static char where[64];
    std::snprintf(where, sizeof(where), "BENCH_HOST_GL=%lx", reinterpret_cast<unsigned long>(&g_desk));

    const Loaded q = load(argv[1]);
    std::vector<uint64_t> words;
    const auto put = [&](const void* p) { words.push_back(reinterpret_cast<uint64_t>(p)); };
    static char no_fixed[] = "-B", zero[] = "0";
    words.push_back(static_cast<uint64_t>(argc - 1 + 2));
    put(argv[1]), put(no_fixed), put(zero);
    for (int i = 2; i < argc; ++i) put(argv[i]);
    words.push_back(0);
    for (char** e = envp; *e; ++e) if (std::strncmp(*e, "LD_", 3) != 0) put(*e);
    put(where), words.push_back(0);
    static uint8_t random[16] = {7, 1, 9, 4, 2, 8, 6, 3, 5, 11, 13, 17, 19, 23, 29, 31};
    const auto aux = [&](uint64_t kind, uint64_t value) { words.push_back(kind), words.push_back(value); };
    aux(AT_PHDR, q.headers), aux(AT_PHENT, sizeof(Elf64_Phdr)), aux(AT_PHNUM, q.count), aux(AT_PAGESZ, 4096), aux(AT_BASE, 0), aux(AT_FLAGS, 0);
    aux(AT_ENTRY, q.entry), aux(AT_UID, getuid()), aux(AT_EUID, geteuid()), aux(AT_GID, getgid()), aux(AT_EGID, getegid()), aux(AT_SECURE, 0);
    aux(AT_HWCAP, getauxval(AT_HWCAP)), aux(AT_HWCAP2, getauxval(AT_HWCAP2)), aux(AT_CLKTCK, 100), aux(AT_RANDOM, reinterpret_cast<uint64_t>(random));
    aux(AT_PLATFORM, getauxval(AT_PLATFORM)), aux(AT_EXECFN, reinterpret_cast<uint64_t>(argv[1])), aux(AT_SYSINFO_EHDR, getauxval(AT_SYSINFO_EHDR)), aux(AT_MINSIGSTKSZ, getauxval(AT_MINSIGSTKSZ));
    aux(AT_NULL, 0);
    const size_t kStack = 64 << 20;
    auto* const stack = static_cast<uint8_t*>(mmap(nullptr, kStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    uint8_t* const at = stack + kStack - 4096 - ((words.size() * 8 + 15) & ~size_t{15});
    std::memcpy(at, words.data(), words.size() * 8);
    __asm__ volatile("movq %0, %%rsp\n\txorl %%edx, %%edx\n\txorl %%ebp, %%ebp\n\tjmp *%1" : : "r"(at), "r"(q.entry) : "rdx", "memory");
    __builtin_unreachable();
}
