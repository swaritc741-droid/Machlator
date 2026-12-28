// The bench only: functions of libSystem and libz that a phone gets from runtime/frameworks/darwin_compat_shims.cpp and
// the system's libz. As much of each as a program of the Swift toolchain needs on a PC.
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#include <zlib.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "loader/dyld_compat.hpp"
#include "loader/symbol_resolver.hpp"
#include "swift_bench.hpp"

using namespace machlator;

// ___chkstk_darwin(rax = bytes): touches the stack a large frame will use. Every register stays as it was.
__asm__(
    ".text\n .globl bench_chkstk\n bench_chkstk:\n"
    "push %rcx\n push %rax\n lea 24(%rsp), %rcx\n"
    "1: cmp $4096, %rax\n jb 2f\n sub $4096, %rcx\n testb $0, (%rcx)\n sub $4096, %rax\n jmp 1b\n"
    "2: sub %rax, %rcx\n testb $0, (%rcx)\n pop %rax\n pop %rcx\n ret\n");
extern "C" void bench_chkstk();
extern "C" void darwin_dispatch_main();

namespace {
// Darwin's numbers of what the limits are for; the first five are Linux's.
int host_limit(int darwin) {
    switch (darwin & 0xff) {
        case 5: return RLIMIT_AS;
        case 6: return RLIMIT_MEMLOCK;
        case 7: return RLIMIT_NPROC;
        case 8: return RLIMIT_NOFILE;
        default: return darwin & 0xff;
    }
}
using Uuid = uint8_t[16];
void unparse(const Uuid u, char* out, bool upper) {
    char* p = out;
    for (int i = 0; i < 16; ++i) {
        p += std::snprintf(p, 3, upper ? "%02X" : "%02x", u[i]);
        if (i == 3 || i == 5 || i == 7 || i == 9) *p++ = '-';
    }
    *p = 0;
}
}  // namespace

void more_of_libsystem(loader::SymbolResolver& r) {
    // Only what is missing: with BENCH_FOUNDATION the runtime's own functions are there.
    auto reg = [&](const char* name, auto fn) {
        if (!std::getenv("BENCH_FOUNDATION") || !r.find("", name)) r.register_host_symbol(name, reinterpret_cast<void*>(fn));
    };
    reg("____chkstk_darwin", &bench_chkstk);
    reg("__dyld_image_count", +[]() -> uint32_t { return bench::dyld().image_count(); });
    reg("__dyld_get_image_header", +[](uint32_t i) { return bench::dyld().image_header(i); });
    reg("__dyld_get_image_name", +[](uint32_t i) { return bench::dyld().image_name(i); });
    reg("__dyld_get_image_vmaddr_slide", +[](uint32_t i) { return bench::dyld().image_vmaddr_slide(i); });
    reg("_compress2", &compress2);
    reg("_compressBound", &compressBound);
    reg("_uncompress", &uncompress);
    reg("_crc32", &crc32);
    reg("_flock", &flock);
    reg("_gethostuuid", +[](uint8_t* u, const void*) { return std::memset(u, 0, 16), 0; });
    reg("_getrlimit", +[](int what, struct rlimit* l) { return getrlimit(host_limit(what), l); });
    reg("_setrlimit", +[](int, const struct rlimit*) { return 0; });
    reg("_getrusage", &getrusage);
    reg("_getsid", &getsid);
    reg("_ioctl", +[](int, unsigned long, void*) { return errno = ENOTTY, -1; });
    reg("_kill", &kill);
    reg("_raise", &raise);
    reg("_logb", static_cast<double (*)(double)>(&::logb));
    reg("_setpriority", +[](int, int, int) { return 0; });
    reg("_malloc_zone_statistics", +[](void*, void* out) { std::memset(out, 0, 32); });
    reg("_posix_spawn_file_actions_init", +[](void**) { return ENOTSUP; });
    reg("_posix_spawn_file_actions_destroy", +[](void**) { return 0; });
    reg("_posix_spawn_file_actions_adddup2", +[](void**, int, int) { return ENOTSUP; });
    reg("_statfs$INODE64", +[](const char*, void* out) { return std::memset(out, 0, 2168), 0; });
    reg("_dispatch_walltime", +[](const struct timespec* t, int64_t delta) -> uint64_t {
        struct timespec now;
        if (!t) clock_gettime(CLOCK_REALTIME, &now), t = &now;
        return static_cast<uint64_t>(-(t->tv_sec * 1000000000ll + t->tv_nsec + delta));
    });
    // Swift's main actor runs CoreFoundation's run loop when the program has CoreFoundation, as every program here has.
    reg("_CFRunLoopRun", &darwin_dispatch_main);
    reg("_uuid_clear", +[](uint8_t* u) { std::memset(u, 0, 16); });
    reg("_uuid_compare", +[](const uint8_t* a, const uint8_t* b) { return std::memcmp(a, b, 16); });
    reg("_uuid_generate_time", +[](uint8_t* u) { arc4random_buf(u, 16); });
    reg("_uuid_parse", +[](const char*, uint8_t*) { return -1; });
    reg("_uuid_unparse", +[](const uint8_t* u, char* out) { unparse(u, out, true); });
    reg("_uuid_unparse_upper", +[](const uint8_t* u, char* out) { unparse(u, out, true); });
    reg("_uuid_unparse_lower", +[](const uint8_t* u, char* out) { unparse(u, out, false); });
}

// av_media.cpp is not in the bench (NEON).
namespace machlator::frameworks::av {
void register_pixel_buffer_class(void*) {}
}  // namespace machlator::frameworks::av
