// The bench of run_swift_test.py: a static x86-64 Android program for WSL that holds the runtime's own loader, libSystem,
// libc++ bridge and ObjC runtime, and loads the x86-64 half of Swift's libraries for macOS (swift.org's toolchain) as a
// Mac program would have them loaded. What is checked is the runtime, not Swift: the libraries are the real ones.
#include <dlfcn.h>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "darwin/darwin_crt.hpp"
#include "darwin/darwin_libsystem_ext.hpp"
#include "darwin/darwin_swift_support.hpp"
#include "darwin/libcxx_bridge.hpp"
#include "loader/dyld_compat.hpp"
#include "objc/objc_runtime.hpp"
#include "frameworks/darwin_compat_shims.hpp"
#include "frameworks/frameworks_core.hpp"
#include "frameworks/frameworks_ext.hpp"
#include "frameworks/host_net.hpp"
#include "swift_bench.hpp"

using namespace machlator;

namespace machlator::darwin {
void init_darwin_sys_context(loader::DyldRuntime* dyld, const std::string& exe_path);
}

// --- objc_msgSend for x86-64 (the runtime's own is arm64 assembly): every message takes the slow lookup --------------
extern "C" void* mlr_objc_lookup_imp(objc::ObjcObject* self, objc::SEL op);
extern "C" void* mlr_objc_lookup_super_imp(objc::ObjcSuper* sup, objc::SEL op);
extern "C" void* mlr_objc_lookup_super1_imp(objc::ObjcSuper* sup, objc::SEL op);
#define SAVE_ARGS                                                                                                   \
    "push %rbp\n mov %rsp, %rbp\n sub $208, %rsp\n and $-16, %rsp\n"                                                 \
    "movups %xmm0, (%rsp)\n movups %xmm1, 16(%rsp)\n movups %xmm2, 32(%rsp)\n movups %xmm3, 48(%rsp)\n"               \
    "movups %xmm4, 64(%rsp)\n movups %xmm5, 80(%rsp)\n movups %xmm6, 96(%rsp)\n movups %xmm7, 112(%rsp)\n"            \
    "mov %rdi, 128(%rsp)\n mov %rsi, 136(%rsp)\n mov %rdx, 144(%rsp)\n mov %rcx, 152(%rsp)\n"                         \
    "mov %r8, 160(%rsp)\n mov %r9, 168(%rsp)\n mov %rax, 176(%rsp)\n"
#define LOAD_ARGS                                                                                                   \
    "mov %rax, %r11\n"                                                                                              \
    "movups (%rsp), %xmm0\n movups 16(%rsp), %xmm1\n movups 32(%rsp), %xmm2\n movups 48(%rsp), %xmm3\n"               \
    "movups 64(%rsp), %xmm4\n movups 80(%rsp), %xmm5\n movups 96(%rsp), %xmm6\n movups 112(%rsp), %xmm7\n"            \
    "mov 128(%rsp), %rdi\n mov 136(%rsp), %rsi\n mov 144(%rsp), %rdx\n mov 152(%rsp), %rcx\n"                         \
    "mov 160(%rsp), %r8\n mov 168(%rsp), %r9\n mov 176(%rsp), %rax\n mov %rbp, %rsp\n pop %rbp\n"
__asm__(
    ".text\n .globl mlr_objc_msgSend\n mlr_objc_msgSend:\n"
    "test %rdi, %rdi\n jz 1f\n" SAVE_ARGS "call mlr_objc_lookup_imp\n" LOAD_ARGS "jmp *%r11\n"
    "1: xor %eax, %eax\n xor %edx, %edx\n xorps %xmm0, %xmm0\n ret\n"
    ".globl bench_msgSend_stret\n bench_msgSend_stret:\n" SAVE_ARGS
    "mov %rsi, %rdi\n mov %rdx, %rsi\n call mlr_objc_lookup_imp\n" LOAD_ARGS "jmp *%r11\n"
    ".globl mlr_objc_msgSendSuper2\n mlr_objc_msgSendSuper2:\n" SAVE_ARGS "call mlr_objc_lookup_super_imp\n" LOAD_ARGS
    "mov (%rdi), %rdi\n jmp *%r11\n"
    ".globl mlr_objc_msgSendSuper\n mlr_objc_msgSendSuper:\n" SAVE_ARGS "call mlr_objc_lookup_super1_imp\n" LOAD_ARGS
    "mov (%rdi), %rdi\n jmp *%r11\n");
extern "C" void bench_msgSend_stret();

// --- Reports ----------------------------------------------------------------------------------------------------------
namespace {
loader::SymbolResolver* g_resolver = nullptr;
loader::DyldRuntime* g_dyld = nullptr;

// The nearest exported name below an address of a loaded image, for a readable stack.
std::string name_of(uintptr_t pc) {
    uintptr_t base = 0;
    const char* image = nullptr;
    char text[400];
    if (!g_dyld || !g_dyld->find_image_for_address(pc, base, image)) {
        std::snprintf(text, sizeof(text), "%#lx (bench)", static_cast<unsigned long>(pc));
        return text;
    }
    loader::LoadedImage* img = g_dyld->find_loaded(image);
    std::string best = "?";
    uint64_t at = 0;
    if (img && img->parsed.has_symtab) {
        const uint8_t* slice = img->parsed.slice_data();
        const auto* syms = reinterpret_cast<const macho::Nlist64*>(slice + img->parsed.symtab.symoff);
        const char* strs = reinterpret_cast<const char*>(slice + img->parsed.symtab.stroff);
        const uint64_t vm = static_cast<uint64_t>(static_cast<intptr_t>(pc) - img->slide);
        for (uint32_t i = 0; i < img->parsed.symtab.nsyms; ++i) {
            if ((syms[i].n_type & 0xe) == 0xe && !(syms[i].n_type & 0xe0) && syms[i].n_value <= vm && syms[i].n_value > at) {
                at = syms[i].n_value;
                best = strs + syms[i].n_strx;
            }
        }
        std::snprintf(text, sizeof(text), "%s + %llu  (%s vm 0x%llx)", best.substr(0, 250).c_str(),
                      static_cast<unsigned long long>(vm - at), loader::dylib_basename(image).c_str(),
                      static_cast<unsigned long long>(vm));
        return text;
    }
    return best;
}

void print_stack(uintptr_t pc, uintptr_t bp, uintptr_t sp) {
    std::fprintf(stderr, "  at %s\n", name_of(pc).c_str());
    if (sp) std::fprintf(stderr, "  [sp] %s\n", name_of(*reinterpret_cast<uintptr_t*>(sp)).c_str());
    for (int i = 0; i < 24 && bp > 0x10000 && !(bp & 7); ++i) {
        const auto* f = reinterpret_cast<const uintptr_t*>(bp);
        if (f[1] < 0x1000) break;
        std::fprintf(stderr, "  by %s\n", name_of(f[1]).c_str());
        if (f[0] <= bp) break;
        bp = f[0];
    }
}

void on_crash(int sig, siginfo_t* si, void* raw) {
    const auto* uc = static_cast<const ucontext_t*>(raw);
    std::fprintf(stderr, "CRASH: signal %d at address %p\n", sig, si->si_addr);
    print_stack(static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]), static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RBP]),
                static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RSP]));
    _exit(3);
}

// An import nobody provides: a stub that says its name when it is called, or a page of zeros for data.
void* unresolved(const std::string& lib, const std::string& sym, loader::ImportUse use) {
    static std::unordered_map<std::string, void*> s_made;
    if (auto it = s_made.find(sym); it != s_made.end()) return it->second;
    std::fprintf(stderr, "UNRESOLVED %s (%s, %s)\n", sym.c_str(), loader::dylib_basename(lib).c_str(),
                 use == loader::ImportUse::kCall ? "called" : use == loader::ImportUse::kAddress ? "address" : "by name");
    static uint8_t* page = nullptr;
    static size_t used = 4096;
    if (used + 64 > 4096) {
        page = static_cast<uint8_t*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        used = 0;
    }
    uint8_t* code = page + used;
    used += 64;
    // mov rdi, name; mov rax, handler; call rax
    auto* name = strdup(sym.c_str());
    void (*handler)(const char*) = +[](const char* n) {
        std::fprintf(stderr, "CALLED WITHOUT AN IMPLEMENTATION: %s\n", n);
        print_stack(reinterpret_cast<uintptr_t>(__builtin_return_address(0)),
                    reinterpret_cast<uintptr_t>(__builtin_frame_address(0)), 0);
        _exit(4);
    };
    const uint8_t head[] = {0x48, 0xbf}, mid[] = {0x48, 0xb8}, tail[] = {0xff, 0xd0};
    std::memcpy(code, head, 2);
    std::memcpy(code + 2, &name, 8);
    std::memcpy(code + 10, mid, 2);
    std::memcpy(code + 12, &handler, 8);
    std::memcpy(code + 20, tail, 2);
    s_made.emplace(sym, code);
    return code;
}
}  // namespace

namespace bench {
int g_checks = 0, g_failed = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) ++g_failed;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    std::fflush(stdout);
}
void* symbol(const char* mangled) {
    void* p = g_resolver->find("", mangled);
    if (!p) {
        std::printf("FAIL no symbol %s\n", mangled);
        ++g_failed;
    }
    return p;
}
loader::DyldRuntime& dyld() { return *g_dyld; }
}  // namespace bench

extern "C" void darwin_set_program_args(int argc, char** argv);  // darwin_sysctl_env.cpp
// A whole program: its libraries, their initializers, its main.
int run_program(const std::string& path, int argc, char** argv) {
    std::string err;
    loader::LoadedImage* const img = g_dyld->load_image(path, err, false);
    if (!img) {
        std::fprintf(stderr, "%s: %s\n", path.c_str(), err.c_str());
        return 5;
    }
    objc::register_macho_objc_metadata(*img);
    darwin_set_program_args(argc, argv);  // CommandLine.arguments
    g_dyld->run_all_initializers();
    static const char* apple_list[2] = {argv[0], nullptr};
    auto* entry = reinterpret_cast<int (*)(int, char**, char**, const char**)>(img->entry_point());
    const int ret = entry(argc, argv, environ, apple_list);
    reinterpret_cast<void (*)(int)>(g_resolver->find("", "_exit"))(ret);
    return ret;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);  // what was checked before a crash is told
    if (argc < 3) {
        std::fprintf(stderr, "usage: swift_bench <folder of the Swift libraries> <case>\n"
                             "       swift_bench <folder of the Swift libraries> program <Mach-O program> [arguments]\n");
        return 2;
    }
    struct sigaction sa {};
    sa.sa_sigaction = &on_crash;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    static uint8_t alt[64 * 1024];
    stack_t ss{};
    ss.ss_sp = alt;
    ss.ss_size = sizeof(alt);
    sigaltstack(&ss, nullptr);
    for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGABRT, SIGFPE}) sigaction(s, &sa, nullptr);

    static loader::SymbolResolver resolver;
    static loader::DyldRuntime dyld(resolver);
    g_resolver = &resolver;
    g_dyld = &dyld;
    const std::string program = argc > 3 ? argv[3] : argv[0];
    darwin::register_darwin_symbols(resolver, &dyld, program);
    darwin::register_libcxx_symbols(resolver);
    // What prepare_for_swift does, and as early: the frameworks give a program with Swift's libraries more methods.
    objc::set_arc_program(true);
    objc::set_raw_class_identity(true);
    objc::register_objc_runtime(resolver);
    // BENCH_FOUNDATION=1: with the runtime's Foundation and the rest of libSystem, in the order of game_runner.cpp.
    if (std::getenv("BENCH_FOUNDATION")) {
        frameworks::register_framework_shims(resolver);
        frameworks::register_extended_framework_shims(resolver);
        objc::register_block_classes();
        frameworks::register_foundation_extras(resolver);
        frameworks::register_darwin_compat_shims(resolver, dyld);
        frameworks::register_host_net_shims(resolver);
    } else {
        darwin::register_libsystem_ext(resolver);
        darwin::register_swift_support(resolver, &dyld, program.substr(program.rfind('/') + 1));
    }
    bench::register_extra(resolver);
    resolver.register_host_symbol("_objc_msgSend_stret", reinterpret_cast<void*>(&bench_msgSend_stret));
    resolver.set_unresolved_handler(&unresolved);
    darwin::init_darwin_sys_context(&dyld, program);
    dyld.set_image_mapped_hook([](loader::LoadedImage& img) { objc::register_macho_objc_metadata(img); });
    dyld.set_before_initializers_hook([] { objc::run_pending_loads(); });
    dyld.set_system_library_dir("/usr/lib/swift/", argv[1]);
    if (std::strcmp(argv[2], "program") == 0 && argc > 3) return run_program(program, argc - 3, argv + 3);
    return bench::run(argv[2], argc - 3, argv + 3);
}
