/* Build options of libmlr_sqlite3.so (included first with -include by android-app/CMakeLists.txt and
   tools/build_apk.py). The features macOS's own /usr/lib/libsqlite3.dylib has that a game may use: column metadata
   (SQLitePCL's providers call sqlite3_column_table_name and the like), FTS3/4/5, R*Tree, math functions, unlock_notify.
   Temporary tables in memory: Android has no /var/tmp, /usr/tmp or /tmp an app may write to. */
#define SQLITE_THREADSAFE 1
#define SQLITE_ENABLE_COLUMN_METADATA 1
#define SQLITE_ENABLE_FTS3 1
#define SQLITE_ENABLE_FTS3_PARENTHESIS 1
#define SQLITE_ENABLE_FTS4 1
#define SQLITE_ENABLE_FTS5 1
#define SQLITE_ENABLE_RTREE 1
#define SQLITE_ENABLE_MATH_FUNCTIONS 1
#define SQLITE_ENABLE_UNLOCK_NOTIFY 1
#define SQLITE_TEMP_STORE 2
#define HAVE_USLEEP 1
/* The runtime's file system calls (mlr_sqlite_glue.c). */
#define SQLITE_EXTRA_INIT_MUTEXED mlr_sqlite_extra_init
