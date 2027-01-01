// Parts of an app's process that the bench has not: the Android log, the dynamic linker, the file layer of games run from
// a PC, the crash report, and the functions of the runtime that are arm64 assembly.
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <link.h>
#include <malloc.h>

#include "vfs/net_vfs.hpp"

extern "C" {
// The runtime's own log goes to stderr with MLR_BENCH_LOG=1; warnings and errors always do.
int __android_log_print(int prio, const char* tag, const char* fmt, ...) {
    static const bool all = std::getenv("MLR_BENCH_LOG") != nullptr;
    if (prio < 5 && !all && std::strcmp(tag, "MLR_X86") != 0) return 0;
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "[%s] ", tag);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
    va_end(ap);
    return 1;
}
void* __real_malloc(size_t n) { return malloc(n); }
void* __real_calloc(size_t n, size_t s) { return calloc(n, s); }
void* __real_realloc(void* p, size_t n) { return realloc(p, n); }
void __real_free(void* p) { free(p); }
int __real_posix_memalign(void** p, size_t a, size_t n) { return posix_memalign(p, a, n); }
size_t __real_malloc_usable_size(const void* p) { return malloc_usable_size(p); }
ssize_t __real_getline(char** l, size_t* n, FILE* f) { return getline(l, n, f); }
void* dlopen(const char*, int) { return nullptr; }
char* dlerror() { return const_cast<char*>("no dynamic linker in the bench"); }
// The program's own segments, for the unwinder (loader/macho_unwind.cpp): a static program is its only module.
extern const char __ehdr_start[];
static int own_module(int (*cb)(dl_phdr_info*, size_t, void*), void* data) {
    const auto* const head = reinterpret_cast<const ElfW(Ehdr)*>(__ehdr_start);
    dl_phdr_info info{};
    info.dlpi_name = "";
    info.dlpi_phdr = reinterpret_cast<const ElfW(Phdr)*>(__ehdr_start + head->e_phoff);
    info.dlpi_phnum = head->e_phnum;
    return cb(&info, sizeof(info), data);
}
void* dlsym(void*, const char* name) {
    return std::strcmp(name, "dl_iterate_phdr") == 0 ? reinterpret_cast<void*>(&own_module) : nullptr;
}
int dladdr(const void*, Dl_info*) { return 0; }

#define NOT_HERE(name)                                                      \
    void name() {                                                           \
        std::fprintf(stderr, "CALLED: %s, which the bench has not\n", #name); \
        abort();                                                            \
    }
#ifndef __aarch64__
NOT_HERE(darwin_setjmp)
NOT_HERE(darwin_longjmp)
NOT_HERE(darwin_sigsetjmp)
NOT_HERE(darwin_siglongjmp)
NOT_HERE(mlr_ctx_restore)
NOT_HERE(mlr_ctx_start)
NOT_HERE(mlr_darwin_execl)
NOT_HERE(mlr_darwin_execle)
NOT_HERE(mlr_darwin_getcontext)
NOT_HERE(mlr_darwin_makecontext)
NOT_HERE(mlr_darwin_sem_open)
#endif
}

namespace machlator::game {
void report_fault(int, void*, void*, const char*) {}
}

namespace machlator::vfs {
bool active() { return false; }
std::string map_path(const std::string& p) { return p; }
OpenPlan plan_open(const std::string& p, int, bool) { return {p, nullptr, 0}; }
void register_fd(int, NetCache::File*) {}
void forget_fd(int) {}
void dup_fd(int, int) {}
bool read_fd(int, void*, size_t, ssize_t&) { return false; }
bool pread_fd(int, void*, size_t, int64_t, ssize_t&) { return false; }
int before_mmap(int, int64_t, size_t) { return 0; }
void advise_fd(int, int64_t, int64_t) {}
bool ensure_fd(int) { return true; }
bool ensure_file(const std::string&) { return true; }
void prepare_create(const std::string&) {}
bool remove_path(const std::string&, bool, int&) { return false; }
bool rename_paths(const std::string&, const std::string&, int&) { return false; }
std::string writable_path(const std::string& p) { return p; }
std::string virtualize(const std::string& p) { return p; }
bool plan_dir(const std::string&, DirPlan&) { return false; }
}  // namespace machlator::vfs