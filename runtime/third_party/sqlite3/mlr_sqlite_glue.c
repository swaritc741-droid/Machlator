/* Machlator's part of libmlr_sqlite3.so (not SQLite's code): the runtime names functions for SQLite's file system calls
   (runtime/darwin/darwin_sqlite.cpp), and they are put into SQLite's table each time it initializes. They cannot be put
   there earlier: finding the VFS initializes SQLite, and a game's sqlite3_config() is only taken before that. */
#include <string.h>

#include "sqlite3.h"

#define MLR_MAX_CALLS 8

static struct {
  const char* name;
  sqlite3_syscall_ptr fn;
} g_calls[MLR_MAX_CALLS];
static int g_n_calls;

/* Before the first sqlite3_* call. `name` must stay valid. */
void mlr_sqlite_set_syscall(const char* name, sqlite3_syscall_ptr fn) {
  int i;
  for (i = 0; i < g_n_calls; ++i) {
    if (strcmp(g_calls[i].name, name) == 0) break;
  }
  if (i == MLR_MAX_CALLS) return;
  g_calls[i].name = name;
  g_calls[i].fn = fn;
  if (i == g_n_calls) ++g_n_calls;
}

/* SQLITE_EXTRA_INIT_MUTEXED (mlr_sqlite_config.h): in sqlite3_initialize(), after the VFSes are registered and before
   any thread sees SQLite initialized. The unix VFSes share one table. */
int mlr_sqlite_extra_init(const char* unused) {
  sqlite3_vfs* vfs = sqlite3_vfs_find("unix");
  int i;
  (void)unused;
  if (!vfs || vfs->iVersion < 3 || !vfs->xSetSystemCall) return g_n_calls ? SQLITE_ERROR : SQLITE_OK;
  for (i = 0; i < g_n_calls; ++i) {
    const int rc = vfs->xSetSystemCall(vfs, g_calls[i].name, g_calls[i].fn);
    if (rc != SQLITE_OK) return rc;
  }
  return SQLITE_OK;
}
