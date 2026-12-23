// SQLite as macOS's /usr/lib/libsqlite3.dylib. Android has none an app may load, so the runtime carries its own build
// (runtime/third_party/sqlite3, libmlr_sqlite3.so). Magic The Gathering Arena (IL2CPP, SQLitePCL) opens its localisation
// database through [DllImport("sqlite3")]: without it, DllNotFoundException and the game quit (log of 2026-12-20).
//
// Most of the C API is the same on both sides (pointers, int, sqlite3_int64, double) and is registered as it is
// (sqlite_exports.inc). Two things are not:
//  - "..." and va_list: Darwin passes variadic arguments on the stack and its va_list is a plain pointer to them;
//    AAPCS64 (bionic, glibc) passes them in registers and has a five-field va_list. Those functions go through the entries
//    below.
//  - file names: SQLite opens its files itself, past the runtime's open(). Its own system call table is pointed at the
//    functions below (mlr_sqlite_glue.c), so every name it uses is mapped like the game's own: sqlite3_open in all its
//    forms, "file:" URIs, ATTACH, journals and WAL files.
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>

#include <sys/stat.h>
#include <sys/types.h>

#include "darwin_abi.hpp"
#include "darwin_va.hpp"

extern "C" int darwin_access(const char* path, int mode);
extern "C" int darwin_mkdir(const char* path, mode_t mode);
extern "C" int darwin_rmdir(const char* path);
extern "C" int darwin_unlink(const char* path);

namespace machlator::darwin {
namespace {

int sq_open(const char* path, int flags, int mode) { return open_game_file(path, flags, mode); }
int sq_stat(const char* path, struct stat* st) { return ::stat(remap_darwin_path(path).c_str(), st); }
// SQLite walks a name's folders with lstat to replace links in it. Here a link counts as what it leads to: the runtime
// knows its files by the names they have (/data/user/0 is a link itself), and a folder Android does not let an app look
// at is no reason to refuse the file below it (SQLite passes over ENOENT only).
int sq_lstat(const char* path, struct stat* st) {
    const int r = sq_stat(path, st);
    if (r != 0 && errno == EACCES) errno = ENOENT;
    return r;
}
int sq_access(const char* path, int mode) { return ::darwin_access(path, mode); }
int sq_unlink(const char* path) { return ::darwin_unlink(path); }
int sq_mkdir(const char* path, mode_t mode) { return ::darwin_mkdir(path, mode); }
int sq_rmdir(const char* path) { return ::darwin_rmdir(path); }

using AnyFn = void (*)();
struct SysCall {
    const char* name;  // in SQLite's table (aSyscall, os_unix.c)
    AnyFn fn;
};
const SysCall kSysCalls[] = {
    {"open", reinterpret_cast<AnyFn>(&sq_open)},     {"stat", reinterpret_cast<AnyFn>(&sq_stat)},
    {"lstat", reinterpret_cast<AnyFn>(&sq_lstat)},   {"access", reinterpret_cast<AnyFn>(&sq_access)},
    {"unlink", reinterpret_cast<AnyFn>(&sq_unlink)}, {"mkdir", reinterpret_cast<AnyFn>(&sq_mkdir)},
    {"rmdir", reinterpret_cast<AnyFn>(&sq_rmdir)},
};

const char* const kPlain[] = {
#define MLR_SQLITE_FN(n) #n,
#include "sqlite_exports.inc"
#undef MLR_SQLITE_FN
};

#if defined(__aarch64__)
// The library's own functions behind the entries below (set by register_sqlite before a game can call one).
char* (*g_vmprintf)(const char*, va_list) = nullptr;
char* (*g_vsnprintf)(int, char*, const char*, va_list) = nullptr;
void (*g_str_vappendf)(void*, const char*, va_list) = nullptr;
void (*g_log)(int, const char*, ...) = nullptr;
void (*g_free)(void*) = nullptr;
int (*g_config)(int, ...) = nullptr;
int (*g_db_config)(void*, int, ...) = nullptr;
int (*g_vtab_config)(void*, int, ...) = nullptr;
#endif

}  // namespace

#if defined(__aarch64__)
// `args`: Darwin's va_list, or the stack pointer at a variadic call: both point at the first argument.
extern "C" {
char* mlr_sqlite_vmprintf(const char* fmt, void* args) { return g_vmprintf(fmt, make_stack_va(args)); }
char* mlr_sqlite_vsnprintf(int n, char* buf, const char* fmt, void* args) {
    return g_vsnprintf(n, buf, fmt, make_stack_va(args));
}
void mlr_sqlite_str_vappendf(void* str, const char* fmt, void* args) { g_str_vappendf(str, fmt, make_stack_va(args)); }
void mlr_sqlite_vlog(int code, const char* fmt, void* args) {
    char* text = g_vmprintf(fmt, make_stack_va(args));
    g_log(code, "%s", text ? text : "");
    g_free(text);
}
// The options take up to three arguments, all int or pointer: three slots are read whatever the option is (they lie in
// the caller's frame) and SQLite looks at those the option has.
int mlr_sqlite_config(int op, const uint64_t* a) { return g_config(op, a[0], a[1], a[2]); }
int mlr_sqlite_db_config(void* db, int op, const uint64_t* a) { return g_db_config(db, op, a[0], a[1], a[2]); }
int mlr_sqlite_vtab_config(void* db, int op, const uint64_t* a) { return g_vtab_config(db, op, a[0]); }

void mlr_darwin_sqlite_mprintf();
void mlr_darwin_sqlite_snprintf();
void mlr_darwin_sqlite_str_appendf();
void mlr_darwin_sqlite_log();
void mlr_darwin_sqlite_config();
void mlr_darwin_sqlite_db_config();
void mlr_darwin_sqlite_vtab_config();
}

__asm__(
    ".text\n"
    ".align 2\n"
    ".global mlr_darwin_sqlite_mprintf\n"
    "mlr_darwin_sqlite_mprintf:\n"
    "  mov x1, sp\n"
    "  b mlr_sqlite_vmprintf\n"
    ".global mlr_darwin_sqlite_snprintf\n"
    "mlr_darwin_sqlite_snprintf:\n"
    "  mov x3, sp\n"
    "  b mlr_sqlite_vsnprintf\n"
    ".global mlr_darwin_sqlite_str_appendf\n"
    "mlr_darwin_sqlite_str_appendf:\n"
    "  mov x2, sp\n"
    "  b mlr_sqlite_str_vappendf\n"
    ".global mlr_darwin_sqlite_log\n"
    "mlr_darwin_sqlite_log:\n"
    "  mov x2, sp\n"
    "  b mlr_sqlite_vlog\n"
    ".global mlr_darwin_sqlite_config\n"
    "mlr_darwin_sqlite_config:\n"
    "  mov x1, sp\n"
    "  b mlr_sqlite_config\n"
    ".global mlr_darwin_sqlite_db_config\n"
    "mlr_darwin_sqlite_db_config:\n"
    "  mov x2, sp\n"
    "  b mlr_sqlite_db_config\n"
    ".global mlr_darwin_sqlite_vtab_config\n"
    "mlr_darwin_sqlite_vtab_config:\n"
    "  mov x2, sp\n"
    "  b mlr_sqlite_vtab_config\n");
#endif

int register_sqlite(void* lib, void* (*sym)(void*, const char*), void (*add)(void*, const char*, void*), void* ctx) {
    // Without the hook SQLite would look for the game's files under their Mac names: no library is better than that.
    auto set_syscall = reinterpret_cast<void (*)(const char*, AnyFn)>(sym(lib, "mlr_sqlite_set_syscall"));
    if (!set_syscall) return 0;
    for (const SysCall& s : kSysCalls) set_syscall(s.name, s.fn);

    int found = 0;
    auto add_as = [&](const char* name, void* fn) {
        ++found;
        add(ctx, (std::string("_") + name).c_str(), fn);
    };
    for (const char* name : kPlain) {
        if (void* fn = sym(lib, name)) add_as(name, fn);
    }
#if defined(__aarch64__)
    auto take = [&](const char* name, auto& slot) {
        slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(sym(lib, name));
        return slot != nullptr;
    };
    if (take("sqlite3_vmprintf", g_vmprintf)) {
        add_as("sqlite3_vmprintf", reinterpret_cast<void*>(&mlr_sqlite_vmprintf));
        add_as("sqlite3_mprintf", reinterpret_cast<void*>(&mlr_darwin_sqlite_mprintf));
        if (take("sqlite3_log", g_log) && take("sqlite3_free", g_free)) {
            add_as("sqlite3_log", reinterpret_cast<void*>(&mlr_darwin_sqlite_log));
        }
    }
    if (take("sqlite3_vsnprintf", g_vsnprintf)) {
        add_as("sqlite3_vsnprintf", reinterpret_cast<void*>(&mlr_sqlite_vsnprintf));
        add_as("sqlite3_snprintf", reinterpret_cast<void*>(&mlr_darwin_sqlite_snprintf));
    }
    if (take("sqlite3_str_vappendf", g_str_vappendf)) {
        add_as("sqlite3_str_vappendf", reinterpret_cast<void*>(&mlr_sqlite_str_vappendf));
        add_as("sqlite3_str_appendf", reinterpret_cast<void*>(&mlr_darwin_sqlite_str_appendf));
    }
    if (take("sqlite3_config", g_config)) add_as("sqlite3_config", reinterpret_cast<void*>(&mlr_darwin_sqlite_config));
    if (take("sqlite3_db_config", g_db_config)) {
        add_as("sqlite3_db_config", reinterpret_cast<void*>(&mlr_darwin_sqlite_db_config));
    }
    if (take("sqlite3_vtab_config", g_vtab_config)) {
        add_as("sqlite3_vtab_config", reinterpret_cast<void*>(&mlr_darwin_sqlite_vtab_config));
    }
#endif
    return found;
}

}  // namespace machlator::darwin
