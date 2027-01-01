#pragma once

#include <cstdint>
#include <ctime>
#include <string>

struct statvfs;

namespace machlator::darwin {

// Darwin errno values (<sys/errno.h>, ELAST = 106). 1..34 have the same numbers as Linux except 11:
// Darwin 11 is EDEADLK, Linux 11 is EAGAIN. Everything above 34 differs.
inline constexpr int kDarwinEPERM = 1;
inline constexpr int kDarwinENOENT = 2;
inline constexpr int kDarwinESRCH = 3;
inline constexpr int kDarwinEINTR = 4;
inline constexpr int kDarwinEIO = 5;
inline constexpr int kDarwinENXIO = 6;
inline constexpr int kDarwinE2BIG = 7;
inline constexpr int kDarwinENOEXEC = 8;
inline constexpr int kDarwinEBADF = 9;
inline constexpr int kDarwinECHILD = 10;
inline constexpr int kDarwinEDEADLK = 11;
inline constexpr int kDarwinENOMEM = 12;
inline constexpr int kDarwinEACCES = 13;
inline constexpr int kDarwinEFAULT = 14;
inline constexpr int kDarwinENOTBLK = 15;
inline constexpr int kDarwinEBUSY = 16;
inline constexpr int kDarwinEEXIST = 17;
inline constexpr int kDarwinEXDEV = 18;
inline constexpr int kDarwinENODEV = 19;
inline constexpr int kDarwinENOTDIR = 20;
inline constexpr int kDarwinEISDIR = 21;
inline constexpr int kDarwinEINVAL = 22;
inline constexpr int kDarwinENFILE = 23;
inline constexpr int kDarwinEMFILE = 24;
inline constexpr int kDarwinENOTTY = 25;
inline constexpr int kDarwinETXTBSY = 26;
inline constexpr int kDarwinEFBIG = 27;
inline constexpr int kDarwinENOSPC = 28;
inline constexpr int kDarwinESPIPE = 29;
inline constexpr int kDarwinEROFS = 30;
inline constexpr int kDarwinEMLINK = 31;
inline constexpr int kDarwinEPIPE = 32;
inline constexpr int kDarwinEDOM = 33;
inline constexpr int kDarwinERANGE = 34;
inline constexpr int kDarwinEAGAIN = 35;
inline constexpr int kDarwinEINPROGRESS = 36;
inline constexpr int kDarwinEALREADY = 37;
inline constexpr int kDarwinENOTSOCK = 38;
inline constexpr int kDarwinEDESTADDRREQ = 39;
inline constexpr int kDarwinEMSGSIZE = 40;
inline constexpr int kDarwinEPROTOTYPE = 41;
inline constexpr int kDarwinENOPROTOOPT = 42;
inline constexpr int kDarwinEPROTONOSUPPORT = 43;
inline constexpr int kDarwinESOCKTNOSUPPORT = 44;
inline constexpr int kDarwinENOTSUP = 45;
inline constexpr int kDarwinEPFNOSUPPORT = 46;
inline constexpr int kDarwinEAFNOSUPPORT = 47;
inline constexpr int kDarwinEADDRINUSE = 48;
inline constexpr int kDarwinEADDRNOTAVAIL = 49;
inline constexpr int kDarwinENETDOWN = 50;
inline constexpr int kDarwinENETUNREACH = 51;
inline constexpr int kDarwinENETRESET = 52;
inline constexpr int kDarwinECONNABORTED = 53;
inline constexpr int kDarwinECONNRESET = 54;
inline constexpr int kDarwinENOBUFS = 55;
inline constexpr int kDarwinEISCONN = 56;
inline constexpr int kDarwinENOTCONN = 57;
inline constexpr int kDarwinESHUTDOWN = 58;
inline constexpr int kDarwinETOOMANYREFS = 59;
inline constexpr int kDarwinETIMEDOUT = 60;
inline constexpr int kDarwinECONNREFUSED = 61;
inline constexpr int kDarwinELOOP = 62;
inline constexpr int kDarwinENAMETOOLONG = 63;
inline constexpr int kDarwinEHOSTDOWN = 64;
inline constexpr int kDarwinEHOSTUNREACH = 65;
inline constexpr int kDarwinENOTEMPTY = 66;
inline constexpr int kDarwinEPROCLIM = 67;
inline constexpr int kDarwinEUSERS = 68;
inline constexpr int kDarwinEDQUOT = 69;
inline constexpr int kDarwinESTALE = 70;
inline constexpr int kDarwinEREMOTE = 71;
inline constexpr int kDarwinEBADRPC = 72;
inline constexpr int kDarwinERPCMISMATCH = 73;
inline constexpr int kDarwinEPROGUNAVAIL = 74;
inline constexpr int kDarwinEPROGMISMATCH = 75;
inline constexpr int kDarwinEPROCUNAVAIL = 76;
inline constexpr int kDarwinENOLCK = 77;
inline constexpr int kDarwinENOSYS = 78;
inline constexpr int kDarwinEFTYPE = 79;
inline constexpr int kDarwinEAUTH = 80;
inline constexpr int kDarwinENEEDAUTH = 81;
inline constexpr int kDarwinEPWROFF = 82;
inline constexpr int kDarwinEDEVERR = 83;
inline constexpr int kDarwinEOVERFLOW = 84;
inline constexpr int kDarwinEBADEXEC = 85;
inline constexpr int kDarwinEBADARCH = 86;
inline constexpr int kDarwinESHLIBVERS = 87;
inline constexpr int kDarwinEBADMACHO = 88;
inline constexpr int kDarwinECANCELED = 89;
inline constexpr int kDarwinEIDRM = 90;
inline constexpr int kDarwinENOMSG = 91;
inline constexpr int kDarwinEILSEQ = 92;
inline constexpr int kDarwinENOATTR = 93;
inline constexpr int kDarwinEBADMSG = 94;
inline constexpr int kDarwinEMULTIHOP = 95;
inline constexpr int kDarwinENODATA = 96;
inline constexpr int kDarwinENOLINK = 97;
inline constexpr int kDarwinENOSR = 98;
inline constexpr int kDarwinENOSTR = 99;
inline constexpr int kDarwinEPROTO = 100;
inline constexpr int kDarwinETIME = 101;
inline constexpr int kDarwinEOPNOTSUPP = 102;
inline constexpr int kDarwinENOPOLICY = 103;
inline constexpr int kDarwinENOTRECOVERABLE = 104;
inline constexpr int kDarwinEOWNERDEAD = 105;
inline constexpr int kDarwinEQFULL = 106;
inline constexpr int kDarwinELAST = 106;

// Darwin open() flags
inline constexpr int kDarwinORdonly = 0x0000;
inline constexpr int kDarwinOWronly = 0x0001;
inline constexpr int kDarwinORdwr = 0x0002;
inline constexpr int kDarwinOAccmode = 0x0003;
inline constexpr int kDarwinONonblock = 0x0004;
inline constexpr int kDarwinOAppend = 0x0008;
inline constexpr int kDarwinOCreat = 0x0200;
inline constexpr int kDarwinOTrunc = 0x0400;
inline constexpr int kDarwinOExcl = 0x0800;
inline constexpr int kDarwinONofollow = 0x0100;
inline constexpr int kDarwinODirectory = 0x00100000;
inline constexpr int kDarwinOCloexec = 0x01000000;

// Darwin mmap() flags
inline constexpr int kDarwinMapShared = 0x0001;
inline constexpr int kDarwinMapPrivate = 0x0002;
inline constexpr int kDarwinMapFixed = 0x0010;
inline constexpr int kDarwinMapJit = 0x0800;
inline constexpr int kDarwinMapAnon = 0x1000;

struct DarwinTimespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};
// The host's time of a futimens / utimensat argument, "now" and "leave as it is" included.
timespec ts_from_darwin(const DarwinTimespec& d);

// Darwin arm64 struct stat (64-bit inodes, 144 bytes)
struct DarwinStat {
    int32_t st_dev;
    uint16_t st_mode;
    uint16_t st_nlink;
    uint64_t st_ino;
    uint32_t st_uid;
    uint32_t st_gid;
    int32_t st_rdev;
    uint32_t _pad0;
    DarwinTimespec st_atimespec;
    DarwinTimespec st_mtimespec;
    DarwinTimespec st_ctimespec;
    DarwinTimespec st_birthtimespec;
    int64_t st_size;
    int64_t st_blocks;
    int32_t st_blksize;
    uint32_t st_flags;
    uint32_t st_gen;
    int32_t st_lspare;
    int64_t st_qspare[2];
};
static_assert(sizeof(DarwinStat) == 144, "DarwinStat size must be 144 bytes");

// Darwin arm64 struct dirent (64-bit inodes)
struct DarwinDirent {
    uint64_t d_ino;
    uint64_t d_seekoff;
    uint16_t d_reclen;
    uint16_t d_namlen;
    uint8_t d_type;
    char d_name[1024];
};

// Darwin struct statvfs (macOS arm64)
struct DarwinStatvfs {
    uint64_t f_bsize;
    uint64_t f_frsize;
    uint32_t f_blocks;
    uint32_t f_bfree;
    uint32_t f_bavail;
    uint32_t f_files;
    uint32_t f_ffree;
    uint32_t f_favail;
    uint64_t f_fsid;
    uint64_t f_flag;
    uint64_t f_namemax;
};

// struct if_data (net/if_var.h): getifaddrs' link entries and sysctl NET_RT_IFLIST.
struct DarwinIfData {
    uint8_t ifi_type, ifi_typelen, ifi_physical, ifi_addrlen, ifi_hdrlen, ifi_recvquota, ifi_xmitquota, ifi_unused1;
    uint32_t ifi_mtu, ifi_metric, ifi_baudrate, ifi_ipackets, ifi_ierrors, ifi_opackets, ifi_oerrors, ifi_collisions,
        ifi_ibytes, ifi_obytes, ifi_imcasts, ifi_omcasts, ifi_iqdrops, ifi_noproto, ifi_recvtiming, ifi_xmittiming;
    int32_t ifi_lastchange_sec, ifi_lastchange_usec;
    uint32_t ifi_unused2, ifi_hwassist, ifi_reserved1, ifi_reserved2;
};
static_assert(sizeof(DarwinIfData) == 96);

// Darwin mach_timebase_info
struct DarwinMachTimebaseInfo {
    uint32_t numer;
    uint32_t denom;
};

// Darwin pthread types
inline constexpr int64_t kDarwinMutexSigInit = 0x32AAABA7LL;
inline constexpr int64_t kDarwinCondSigInit = 0x3CB0B1BBLL;
inline constexpr int64_t kDarwinRwlockSigInit = 0x2DA8B3B4LL;
inline constexpr int64_t kDarwinOnceSigInit = 0x30B1BCBALL;

struct DarwinPthreadMutex {
    int64_t sig;
    char opaque[56];
};
static_assert(sizeof(DarwinPthreadMutex) == 64);

struct DarwinPthreadMutexAttr {
    int64_t sig;
    char opaque[8];
};

struct DarwinPthreadCond {
    int64_t sig;
    char opaque[40];
};
static_assert(sizeof(DarwinPthreadCond) == 48);

struct DarwinPthreadCondAttr {
    int64_t sig;
    char opaque[8];
};

struct DarwinPthreadRwlock {
    int64_t sig;
    char opaque[192];
};

struct DarwinPthreadRwlockAttr {
    int64_t sig;
    char opaque[16];
};

struct DarwinPthreadAttr {
    int64_t sig;
    char opaque[56];
};

struct DarwinPthreadOnce {
    int64_t sig;
    char opaque[8];
};

// darwin_signals.cpp. For the runtime's crash handler, first thing: a hardware fault in the guest's MAP_JIT code is
// handed to the guest's own handler for that signal (kept aside by darwin_sigaction), in Darwin's siginfo / ucontext
// layouts. true = the guest handled it and the context was updated: return from the signal. Async-signal-safe.
bool guest_fault_dispatch(int linux_sig, void* siginfo, void* ucontext);
// The same for faults whose pc is in [start, end): code of a guest library that takes its own faults as answers (the
// Java VM). Not for a library whose handler only reports crashes. Up to 64 ranges; before that code runs.
void add_guest_fault_range(uintptr_t start, uintptr_t end);
// For a program that finds writes to its memory by making pages read-only and taking the fault: a refused access
// (SIGSEGV, SIGBUS) goes to its own handler first, whatever code made it (the C library's memcpy, the runtime's). When
// the handler returns the access runs again, as on a Mac.
void set_guest_takes_page_faults(bool on);
// DISPATCH_SOURCE_TYPE_MEMORYPRESSURE fires (memory_pressure.hpp): for a program known to give back what it can then. Off,
// such a source is kept and stays silent.
void set_memory_pressure_events(bool on);
// For a program that maps code itself: called before memory outside MAP_JIT becomes executable (mprotect, vm_protect),
// with the memory still as it was. Faults in that code go to the program's handler too.
// room (may be null): told of the free address space the runtime adds on both sides of what such a program reserves for
// its code, up to a branch away from it: [start, start + bytes), mapped without access. grows_up: it lies above the
// code, its low end is the near one.
void set_exec_memory_hook(void (*hook)(void* addr, size_t len),
                          void (*room)(void* start, size_t bytes, bool grows_up) = nullptr);
void (*code_room_hook())(void*, size_t, bool);
void before_memory_becomes_executable(void* addr, size_t len, int prot);
// _exit from inside a handler that got a fault: the runtime's crash report first (the handler's own text knows nothing
// of Android). Nothing when the calling thread is not in one.
void report_fault_being_handled(const char* follow_up);

int linux_errno_to_darwin(int linux_err);
int darwin_errno_to_linux(int darwin_err);
extern "C" const char* darwin_strerror(int darwin_err);  // the text of a Darwin errno value
int* darwin_errno_ptr();
void sync_darwin_errno_from_host();

// The program's __PAGEZERO is smaller than 4 GiB (an Intel one, -pagezero_size): mmap gives it memory above that size, below
// 4 GiB, where it asks for it and it is free (darwin_memory.cpp).
void allow_low_memory(uint64_t page_zero);

// Descriptors the game owns (darwin_errno_fs.cpp). Every shim that hands the game a new descriptor passes it through
// guest_fd_adopt (returns fd; negative values pass through, errno untouched); the game's close() closes only adopted
// descriptors and answers EBADF (logged) for any other number, so a double close or a stale handle never closes one
// of Android's. guest_fd_to_stdio: the game gave fd to fdopen(). guest_fd_check_replace: false (EBADF set, logged)
// when dup2 onto `to` would close an open descriptor the game does not hold. guest_fd_stdio_seen: fd belongs to a FILE
// the game holds (fopen, fileno): read / write / lseek / fstat on it are not refused even if the game once closed an
// earlier descriptor with this number.
int guest_fd_adopt(int fd);
// A kqueue belongs to the open file description, shared by every duplicate descriptor.
void kqueue_note_dup(int from, int to);  // `to`: a new number (dup, F_DUPFD)
int kqueue_dup2(int from, int to);      // dup2() itself, errno as it leaves it
void kqueue_note_close(int fd);
// A thread is about to block in recv / accept on the game's socket (+1), or came back (-1).
void socket_wait_add(int fd, int delta);
void guest_fd_to_stdio(int fd);
void guest_fd_stdio_seen(int fd);
bool guest_fd_check_replace(int to, const void* caller);

// Path remapping (macOS bundle / sandbox paths -> Android game/save paths)
void set_path_mappings(const std::string& app_bundle_dir, const std::string& user_data_dir);
std::string remap_darwin_path(const char* path);
// statvfs of a host path as a Mac answers it: a Mac has one volume, so the space of "/" is the space the game writes
// to. Android's and some Linux hosts' "/" is a small read-only image with 0 bytes free; then the answer is the volume
// of the user's folder. 0, or -1 with errno. Every free space question of a game goes through it.
int host_volume_stat(const std::string& host_path, struct ::statvfs* out);
// The standard /System/Library/CoreServices/SystemVersion.plist (macOS 15.5, the version the rest of the runtime
// reports). The runtime has no /System: remap_darwin_path serves this text as a file under the user data dir.
const char* system_version_plist();
// A shim is about to write or make this host path past the darwin_* file calls: the table of the game's folder
// (darwin_errno_fs.cpp) must not answer for it from before. `names`: the path itself goes away or moves.
void note_host_path_changed(const std::string& host, bool names = false);
// open(2) of a game's path for a host library that opens files itself (SQLite): the path mapped, the bundle's table and
// a network game's overlay kept right. Host flags, host errno.
int open_game_file(const char* path, int host_flags, int mode);
// darwin_sqlite.cpp: registers libmlr_sqlite3.so (`lib`, functions found with `sym`) under the Darwin names through
// `add`; how many functions there are.
int register_sqlite(void* lib, void* (*sym)(void*, const char*), void (*add)(void*, const char*, void*), void* ctx);
// A macOS install path of the game ("/Applications/<name>/") that the game opens by its full name: served from the
// game folder (set_path_mappings' app_bundle_dir). Profiles name it; logged once.
void add_game_path_alias(const std::string& macos_dir);
// Serves host_path (a file the runtime wrote into its own data folder) for every game path that ends with suffix
// (ASCII case-insensitive), so a game file can be changed without touching the read-only game folder. Logged once per
// suffix when first served.
void set_game_file_override(const std::string& suffix, const std::string& host_path);
// Lists `name` in the game folder that ends with dir_suffix ("/engine/config", no trailing slash, ASCII case-insensitive)
// while host_path exists, for games that find their files by listing a folder. What opening it gives is
// set_game_file_override's. One entry per folder; call it before the game starts.
void add_virtual_dir_entry(const std::string& dir_suffix, const std::string& name, const std::string& host_path);
// Every listing the game reads of a folder whose path holds `folder_part` (case ignored) is logged, with its names and
// how many end with `counted_ext` ("" = no count), again only when they change. A game profile, before the game starts.
void add_logged_dir_listing(const std::string& folder_part, const std::string& counted_ext);

// Called at every C++ throw of the game (__cxa_throw, libcxx_bridge.cpp) with the thrown object and the name of its type,
// on the throwing thread, before the throw goes on. One observer; an engine module's (Unity's IL2CPP exceptions).
using ThrowObserver = void (*)(void* thrown, const char* type_name);
void set_throw_observer(ThrowObserver fn);

// dlsym on the library with this file name is answered by `fn` alone (the C name without '_'; null = no such symbol).
// Before the game starts; one library (gog_services.cpp).
using DlsymOverrideFn = void* (*)(const char* symbol);
void set_dlsym_override(const std::string& image_basename, DlsymOverrideFn fn);

// dlsym on the library with this file name passes through `fn`: it gets the symbol's C name (without '_') and the
// address the library itself has for it (null: none), and returns what the caller gets; `real` back leaves the answer
// as it is. For a function of a loaded library that needs a word of the runtime's own (steam_bridge.cpp: which
// add-ons the launcher installed). Before the game starts; one hook per library.
using DlsymHookFn = void* (*)(const char* symbol, void* real);
void set_dlsym_hook(const std::string& image_basename, DlsymHookFn fn);

// dlsym on the runtime's own libraries (the pseudo handle of a host-provided library, RTLD_DEFAULT) that found nothing
// asks `fn` last (the C name without '_'; null = no such symbol). For a stand-in that answers a whole family of names
// (discord_stub.cpp: Discord_* functions an SDK newer than the stub's table has). Before the game starts.
void set_dlsym_fallback(DlsymOverrideFn fn);

// CoreCLR (Godot Mono games) opens macOS's /usr/lib/libicucore.dylib for globalization. Android's system ICU is split
// across libicuuc.so and libicui18n.so (the same pair .NET itself opens on Android); this looks a name of ICU's C API up
// in both and returns null when neither has it. Registered with set_dlsym_fallback.
void* icu_host_dlsym(const char* symbol);

// File I/O journal (darwin_errno_fs.cpp): failed and short reads of the game's files, and the files it opened last.
// write_file_io_report: one summary line ("File reads: N failed, M short in K file(s)"); with `details` (a crash on
// the game's own check) also the last read problems, the files opened last and a conclusion. Async-signal-tolerant:
// fixed arrays, no allocation; `emit` gets one finished line at a time.
void journal_open(const char* path);
void write_file_io_report(void (*emit)(const char*), bool details);

// What the game's threads together spent in open and read calls, for the report on a pause (performance diagnostics only).
struct FileUse {
    uint64_t opens = 0, open_ns = 0, reads = 0, read_ns = 0, read_bytes = 0;
};
void set_file_timing(bool on);
FileUse file_use();

}  // namespace machlator::darwin
