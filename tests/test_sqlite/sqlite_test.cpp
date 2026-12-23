// SQLite as a macOS game gets it: register_sqlite (runtime/darwin/darwin_sqlite.cpp) looks every function of
// sqlite_exports.inc up by name, as the runtime does with dlsym on libmlr_sqlite3.so, and registers it under its Darwin
// name. The test then uses databases only through what was registered:
//  - the calls SQLitePCL makes (Magic The Gathering Arena): version, open_v2, prepare_v2, bind, step, column_*, close;
//  - file names a Mac has ("/Mac/..." here), in every way SQLite takes them: open, open16, open_v2, "file:" URIs, ATTACH,
//    and the journal and WAL files it makes itself.
// The entries for "..." and va_list are arm64 code and not run here (the runner checks that they are in the build).
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "darwin/darwin_abi.hpp"
#include "third_party/sqlite3/sqlite3.h"

extern "C" void mlr_sqlite_set_syscall(const char* name, sqlite3_syscall_ptr fn);

namespace {
std::string g_dir;                    // the host folder "/Mac" stands for
std::set<std::string> g_opened;       // names SQLite opened, as it gave them
std::map<std::string, void*> g_lib;   // what dlsym on the library would answer
std::map<std::string, void*> g_darwin;  // what the runtime registered (Darwin names)
int g_failed = 0;
void check(bool ok, const char* what) {
    if (!ok) ++g_failed;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}
template <typename F>
F fn(const char* darwin_name) {
    auto it = g_darwin.find(darwin_name);
    return it == g_darwin.end() ? nullptr : reinterpret_cast<F>(it->second);
}
bool on_host(const std::string& name) { return ::access((g_dir + "/" + name).c_str(), F_OK) == 0; }
}  // namespace

// The darwin layer's side (darwin_errno_fs.cpp): "/Mac/x" is <dir>/x.
namespace machlator::darwin {
std::string remap_darwin_path(const char* path) {
    const std::string p = path ? path : "";
    return p.rfind("/Mac/", 0) == 0 ? g_dir + p.substr(4) : p;
}
int open_game_file(const char* path, int host_flags, int mode) {
    g_opened.insert(path);
    return ::open(remap_darwin_path(path).c_str(), host_flags, mode);
}
}  // namespace machlator::darwin
using machlator::darwin::remap_darwin_path;
extern "C" int darwin_access(const char* path, int mode) { return ::access(remap_darwin_path(path).c_str(), mode); }
extern "C" int darwin_mkdir(const char* path, mode_t mode) { return ::mkdir(remap_darwin_path(path).c_str(), mode); }
extern "C" int darwin_rmdir(const char* path) { return ::rmdir(remap_darwin_path(path).c_str()); }
extern "C" int darwin_unlink(const char* path) { return ::unlink(remap_darwin_path(path).c_str()); }

int main(int argc, char** argv) {
    char dir[256];
    std::snprintf(dir, sizeof dir, "%s/mlr_sqlite_XXXXXX", argc > 1 ? argv[1] : "/tmp");
    if (!::mkdtemp(dir)) {
        std::printf("FAIL no folder %s\n", dir);
        return 1;
    }
    g_dir = dir;

#define MLR_SQLITE_FN(n) g_lib[#n] = reinterpret_cast<void*>(&n);
#include "darwin/sqlite_exports.inc"
#undef MLR_SQLITE_FN
    const size_t listed = g_lib.size();
    auto sym = +[](void*, const char* n) -> void* {
        auto it = g_lib.find(n);
        return it == g_lib.end() ? nullptr : it->second;
    };
    auto add = +[](void*, const char* n, void* f) { g_darwin[n] = f; };
    check(machlator::darwin::register_sqlite(nullptr, sym, add, nullptr) == 0 && g_darwin.empty(),
          "a library without the file system hook is not offered");
    g_lib["mlr_sqlite_set_syscall"] = reinterpret_cast<void*>(&mlr_sqlite_set_syscall);
    const int found = machlator::darwin::register_sqlite(nullptr, sym, add, nullptr);
    char line[160];
    std::snprintf(line, sizeof line, "every listed function registered (%d of %zu)", found, listed);
    check(found == static_cast<int>(listed) && g_darwin.size() == listed, line);
    check(g_darwin.count("_sqlite3_prepare_v2") && g_darwin.count("_sqlite3_column_text") && g_darwin.count("_sqlite3_step"),
          "Darwin names have the leading underscore");
    bool raw = false;
    for (const char* n : {"mprintf", "vmprintf", "snprintf", "vsnprintf", "str_appendf", "str_vappendf", "log", "config",
                          "db_config", "vtab_config", "test_control"}) {
        raw = raw || g_lib.count(std::string("sqlite3_") + n);
    }
    check(!raw, "no function with \"...\" or a va_list is registered as it is");

    // The hook is set and SQLite is still not initialized: a game may configure it first.
    check(sqlite3_config(SQLITE_CONFIG_URI, 1) == SQLITE_OK, "sqlite3_config is still taken after the registration");
    auto version = fn<int (*)()>("_sqlite3_libversion_number");
    check(version && version() == SQLITE_VERSION_NUMBER, "sqlite3_libversion_number (SQLitePCL's first call)");

    sqlite3* db = nullptr;
    auto open_v2 = fn<int (*)(const char*, sqlite3**, int, const char*)>("_sqlite3_open_v2");
    check(open_v2 && open_v2("/Mac/loc.db", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK && db,
          "open_v2 creates the database file");
    check(on_host("loc.db"), "... in the folder the Mac name stands for");
    auto filename = fn<const char* (*)(sqlite3*, const char*)>("_sqlite3_db_filename");
    check(std::strcmp(filename(db, "main"), "/Mac/loc.db") == 0, "db_filename is the name the game gave");
    auto exec_fn = fn<int (*)(sqlite3*, const char*, int (*)(void*, int, char**, char**), void*, char**)>("_sqlite3_exec");
    auto exec = [&](sqlite3* d, const char* sql) { return exec_fn(d, sql, nullptr, nullptr, nullptr); };
    check(exec(db, "CREATE TABLE loc(key TEXT PRIMARY KEY, text TEXT, n INTEGER, f REAL)") == SQLITE_OK,
          "exec CREATE TABLE");
    auto prepare = fn<int (*)(sqlite3*, const char*, int, sqlite3_stmt**, const char**)>("_sqlite3_prepare_v2");
    auto bind_text = fn<int (*)(sqlite3_stmt*, int, const char*, int, void (*)(void*))>("_sqlite3_bind_text");
    auto bind_int64 = fn<int (*)(sqlite3_stmt*, int, sqlite3_int64)>("_sqlite3_bind_int64");
    auto bind_double = fn<int (*)(sqlite3_stmt*, int, double)>("_sqlite3_bind_double");
    auto step = fn<int (*)(sqlite3_stmt*)>("_sqlite3_step");
    auto finalize = fn<int (*)(sqlite3_stmt*)>("_sqlite3_finalize");
    sqlite3_stmt* st = nullptr;
    check(prepare(db, "INSERT INTO loc VALUES(?1, ?2, ?3, ?4)", -1, &st, nullptr) == SQLITE_OK, "prepare_v2 INSERT");
    bind_text(st, 1, "MainNav/Play", -1, SQLITE_TRANSIENT);
    bind_text(st, 2, "Jouer \xc3\xa0 Ar\xc3\xa8ne", -1, SQLITE_TRANSIENT);  // UTF-8
    bind_int64(st, 3, 6279135188200LL);
    bind_double(st, 4, 2.5);
    check(step(st) == SQLITE_DONE, "step INSERT");
    finalize(st);
    check(prepare(db, "SELECT text, n, f FROM loc WHERE key = ?1", -1, &st, nullptr) == SQLITE_OK, "prepare_v2 SELECT");
    bind_text(st, 1, "MainNav/Play", -1, SQLITE_STATIC);
    check(step(st) == SQLITE_ROW, "step SELECT gives a row");
    auto col_text = fn<const unsigned char* (*)(sqlite3_stmt*, int)>("_sqlite3_column_text");
    auto col_int64 = fn<sqlite3_int64 (*)(sqlite3_stmt*, int)>("_sqlite3_column_int64");
    auto col_double = fn<double (*)(sqlite3_stmt*, int)>("_sqlite3_column_double");
    check(std::strcmp(reinterpret_cast<const char*>(col_text(st, 0)), "Jouer \xc3\xa0 Ar\xc3\xa8ne") == 0, "column_text (UTF-8)");
    check(col_int64(st, 1) == 6279135188200LL, "column_int64");
    check(col_double(st, 2) == 2.5, "column_double");
    auto col_table = fn<const char* (*)(sqlite3_stmt*, int)>("_sqlite3_column_table_name");
    check(col_table && std::strcmp(col_table(st, 0), "loc") == 0, "column_table_name (column metadata built in)");
    finalize(st);

    check(exec(db, "BEGIN; UPDATE loc SET n = 1") == SQLITE_OK && g_opened.count("/Mac/loc.db-journal") &&
              on_host("loc.db-journal"),
          "a transaction's journal is beside the database");
    check(exec(db, "COMMIT") == SQLITE_OK && !on_host("loc.db-journal"), "... and removed by the commit");
    check(exec(db, "ATTACH '/Mac/second.db' AS b; CREATE TABLE b.t(x); INSERT INTO b.t VALUES(7)") == SQLITE_OK &&
              on_host("second.db"),
          "ATTACH takes a Mac name");
    check(exec(db, "ATTACH 'file:/Mac/third.db?mode=rwc' AS c; CREATE TABLE c.t(x)") == SQLITE_OK && on_host("third.db"),
          "a file: URI takes a Mac name");
    check(exec(db, "PRAGMA journal_mode=WAL; INSERT INTO loc(key) VALUES('wal')") == SQLITE_OK && on_host("loc.db-wal") &&
              on_host("loc.db-shm"),
          "WAL and shared memory files are beside the database");
    auto close = fn<int (*)(sqlite3*)>("_sqlite3_close_v2");
    check(close && close(db) == SQLITE_OK && !on_host("loc.db-wal"), "close_v2, the WAL file is gone");

    auto open = fn<int (*)(const char*, sqlite3**)>("_sqlite3_open");
    db = nullptr;
    check(open("/Mac/loc.db", &db) == SQLITE_OK && exec(db, "SELECT n FROM loc") == SQLITE_OK, "sqlite3_open finds it again");
    close(db);
    auto open16 = fn<int (*)(const void*, sqlite3**)>("_sqlite3_open16");
    db = nullptr;
    check(open16(u"/Mac/second.db", &db) == SQLITE_OK && exec(db, "SELECT x FROM t") == SQLITE_OK, "sqlite3_open16 too");
    close(db);
    db = nullptr;
    check(open_v2("/Mac/none.db", &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_CANTOPEN && !on_host("none.db"),
          "a missing file is SQLITE_CANTOPEN");
    close(db);
    // The host's own name of a file (what NSHomeDirectory gives a game) is taken as well.
    db = nullptr;
    check(open((g_dir + "/loc.db").c_str(), &db) == SQLITE_OK && exec(db, "SELECT n FROM loc") == SQLITE_OK,
          "a host name works unchanged");
    close(db);
    db = nullptr;
    check(open(":memory:", &db) == SQLITE_OK && exec(db, "CREATE TABLE m(x)") == SQLITE_OK, ":memory:");
    close(db);

    // SQLite shut down and started again keeps the runtime's calls.
    check(fn<int (*)()>("_sqlite3_shutdown")() == SQLITE_OK, "shutdown");
    db = nullptr;
    check(open("/Mac/again.db", &db) == SQLITE_OK && exec(db, "CREATE TABLE a(x)") == SQLITE_OK && on_host("again.db"),
          "Mac names after a new start of SQLite");
    close(db);

    for (const char* f : {"loc.db", "second.db", "third.db", "again.db"}) ::unlink((g_dir + "/" + f).c_str());
    check(::rmdir(dir) == 0, "no other file was left in the folder");
    std::printf("%s\n", g_failed ? "FAILED" : "all passed");
    return g_failed ? 1 : 0;
}
