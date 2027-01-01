// The PC's real OpenGL instead of the one that draws nothing: the bench's side of host_gl.cpp. Included by bench_gl.cpp.
// BENCH_GL_PICTURES=<folder> writes framebuffer 0 of every BENCH_GL_EVERYth frame (60) there, as a .ppm.
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "host_gl.hpp"

namespace host_gl {
constexpr struct { const char* name; const char* notation; } kNotations[] = {
#include "gl_notations.inc"  // run_runtime_test.py makes it of gl_signatures.inc
};
constexpr struct { const char* name; const char* notation; } kEglNotations[] = {
    {"eglGetError", "i()"}, {"eglInitialize", "u(ppp)"}, {"eglQueryString", "p(pi)"}, {"eglBindAPI", "u(u)"}, {"eglChooseConfig", "u(pppip)"},
    {"eglGetConfigAttrib", "u(ppip)"}, {"eglCreateContext", "p(pppp)"}, {"eglDestroyContext", "u(pp)"}, {"eglCreatePbufferSurface", "p(ppp)"},
    {"eglDestroySurface", "u(pp)"}, {"eglMakeCurrent", "u(pppp)"}, {"eglReleaseThread", "u()"}, {"eglGetPlatformDisplay", "p(upp)"}};

Desk* desk()
{
    static Desk* const d = [] {
        const char* const at = std::getenv("BENCH_HOST_GL");
        auto* const p = at ? reinterpret_cast<Desk*>(std::strtoull(at, nullptr, 16)) : nullptr;
        if (p && p->magic != Desk{}.magic) std::fprintf(stderr, "[HOST_GL] the PC's side is not where it says\n"), std::abort();
        return p;
    }();
    return d;
}

struct Seat {
    Slot* slot = nullptr;
    ~Seat();
};
thread_local Seat t_seat;

void ask(Slot& s, uint32_t what)
{
    s.what = what;
    s.state.store(kAsked, std::memory_order_release);
    syscall(SYS_futex, &s.state, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
    for (int i = 0; i < 400 && s.state.load(std::memory_order_acquire) == kAsked; ++i) __asm__ volatile("yield");
    while (s.state.load(std::memory_order_acquire) == kAsked) syscall(SYS_futex, &s.state, FUTEX_WAIT_PRIVATE, kAsked, nullptr, nullptr, 0);
}
Slot& slot()
{
    if (t_seat.slot) return *t_seat.slot;
    for (Slot& s : desk()->slots) {
        uint32_t free = 0;
        if (s.taken.compare_exchange_strong(free, 1)) return *(t_seat.slot = &s);
    }
    std::fprintf(stderr, "[HOST_GL] more threads use OpenGL than there are places\n");
    std::abort();
}
Seat::~Seat()
{
    if (!slot) return;
    ask(*slot, kLeave);
    slot->taken.store(0, std::memory_order_release);
    slot = nullptr;
}

struct Function { const char* name; const char* notation; void* host; uint32_t stack_words; };
std::atomic<uint32_t> g_frames{0};
// BENCH_GL_TRACE=<frame>: every call of that frame, on standard error; 0: what comes before the first one.
bool traced()
{
    static const uint32_t s_which = [] { const char* e = std::getenv("BENCH_GL_TRACE"); return e ? static_cast<uint32_t>(std::atoi(e)) : ~0u; }();
    return g_frames.load(std::memory_order_relaxed) == s_which;
}
void trace(const Function* f, const uint64_t* regs, const uint64_t* stack, uint64_t result)
{
    std::string text = "[GL " + std::to_string(gettid()) + "] " + f->name + "(";
    uint32_t whole = 0, real = 0, on_stack = 0;
    for (const char* p = std::strchr(f->notation, '(') + 1; *p != ')'; ++p) {
        char one[40];
        if (*p == 'f' || *p == 'd') {
            const uint64_t v = real < 8 ? regs[8 + real] : stack[on_stack++];
            ++real;
            float as_float = 0;
            double as_double = 0;
            std::memcpy(&as_float, &v, 4), std::memcpy(&as_double, &v, 8);
            std::snprintf(one, sizeof(one), "%g", *p == 'f' ? static_cast<double>(as_float) : as_double);
        } else {
            const uint64_t v = whole < 8 ? regs[whole] : stack[on_stack++];
            ++whole;
            std::snprintf(one, sizeof(one), *p == 'i' ? "%d" : "%#llx", *p == 'i' ? static_cast<int>(v) : static_cast<long long>(std::strchr("puUBbhH", *p) && *p != 'p' ? static_cast<uint32_t>(v) : v));
        }
        text += one;
        if (p[1] != ')') text += ", ";
    }
    text += ")";
    if (f->notation[0] != 'v') text += " = " + std::to_string(static_cast<uint32_t>(result));
    std::fprintf(stderr, "%s\n", text.c_str());
}

void frame()
{
    static const char* const s_to = std::getenv("BENCH_GL_PICTURES");
    static const uint32_t s_every = [] { const char* e = std::getenv("BENCH_GL_EVERY"); return e ? static_cast<uint32_t>(std::atoi(e)) : 60u; }();
    const uint32_t n = ++g_frames;
    if (n % s_every != 0) return;
    std::fprintf(stderr, "[HOST_GL] frame %u\n", n);
    if (!s_to) return;
    char path[512];
    std::snprintf(path, sizeof(path), "%s/%06u.ppm", s_to, n);
    Slot& s = slot();
    s.notation = path;
    ask(s, kPicture);
}

extern "C" __attribute__((used)) uint64_t bench_host_gl_call(const Function* f, const uint64_t* regs, const uint64_t* stack)
{
    Slot& s = slot();
    if (!std::strcmp(f->name, "glDebugMessageCallback")) return ask(s, kListen), 0;  // the function given is arm64's: the PC prints instead
    s.function = f->host, s.notation = f->notation;
    std::memcpy(s.whole, regs, sizeof(s.whole)), std::memcpy(s.real, regs + 8, sizeof(s.real));
    std::memcpy(s.stack, stack, f->stack_words * 8);
    ask(s, kCall);
    const uint64_t result = s.result;
    if (traced()) trace(f, regs, stack, result);
    if (!std::strcmp(f->name, "glFlush")) frame();
    return result;
}
// x16: the Function
__asm__(R"(
    .text
    .p2align 2
bench_host_gl_enter:
    stp x29, x30, [sp, #-144]!
    mov x29, sp
    stp x0, x1, [sp, #16]
    stp x2, x3, [sp, #32]
    stp x4, x5, [sp, #48]
    stp x6, x7, [sp, #64]
    stp d0, d1, [sp, #80]
    stp d2, d3, [sp, #96]
    stp d4, d5, [sp, #112]
    stp d6, d7, [sp, #128]
    mov x0, x16
    add x1, sp, #16
    add x2, sp, #144
    bl bench_host_gl_call
    ldp x29, x30, [sp], #144
    ret
)");
extern "C" void bench_host_gl_enter();

// The function of that name as something arm64 code can call; nullptr where the PC has none or its arguments are unknown.
void* function(const char* name)
{
    static std::mutex s_mtx;
    static std::unordered_map<std::string, void*> s_made;
    static uint32_t* s_at = nullptr;
    static size_t s_left = 0;
    std::lock_guard lock(s_mtx);
    if (auto it = s_made.find(name); it != s_made.end()) return it->second;
    const char* notation = nullptr;
    for (const auto& e : kNotations) if (!std::strcmp(e.name, name)) notation = e.notation;
    for (const auto& e : kEglNotations) if (!std::strcmp(e.name, name)) notation = e.notation;
    if (!std::strcmp(name, "glDebugMessageCallback")) notation = "v(pp)";
    if (!std::strcmp(name, "glDebugMessageControl")) notation = "v(uuuipB)";
    if (!std::strcmp(name, "glEGLImageTargetTexture2DOES")) notation = "v(up)";
    if (!notation) return s_made[name] = nullptr;
    Slot& s = slot();
    s.notation = name;
    ask(s, kFind);
    if (!s.result) return s_made[name] = nullptr;
    uint32_t whole = 0, real = 0;
    for (const char* p = std::strchr(notation, '(') + 1; *p != ')'; ++p) ++(*p == 'f' || *p == 'd' ? real : whole);
    auto* const f = new Function{strdup(name), notation, reinterpret_cast<void*>(s.result), (whole > 8 ? whole - 8 : 0) + (real > 8 ? real - 8 : 0)};
    if (!s_left) {
        s_at = static_cast<uint32_t*>(mmap(nullptr, 65536, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        s_left = 65536 / 32;
    }
    uint32_t* const code = s_at;
    s_at += 8, --s_left;
    code[0] = 0x58000090, code[1] = 0x580000B1, code[2] = 0xD61F0220, code[3] = 0xD503201F;  // ldr x16, +16; ldr x17, +20; br x17; nop
    void* const parts[] = {f, reinterpret_cast<void*>(&bench_host_gl_enter)};
    std::memcpy(code + 4, parts, sizeof(parts));
    __builtin___clear_cache(reinterpret_cast<char*>(code), reinterpret_cast<char*>(code + 8));
    return s_made[name] = code;
}
}  // namespace host_gl
