/*
 * Minimal guest syscall layer for the Android build.
 *
 * The macOS build has src/syscall.c, which maps XNU's BSD and Mach traps onto
 * the host.  Android has neither: here a guest that makes an x86_64 syscall
 * gets the small set a freestanding program needs to start, print, read and
 * exit (Darwin's BSD numbers: exit 1, read 3, write 4, close 6, lseek 199,
 * mmap 197, munmap 73, exit 1).  Everything else is answered ENOSYS, so a
 * program that asks for more fails visibly instead of silently succeeding.
 *
 * The return convention matches the macOS build: success leaves the value in
 * rax, rdx = 0 and the arithmetic flags PF|AF; an error leaves the errno in
 * rax and sets CF|ZF|PF - Darwin's libSystem stubs branch on CF.
 */
#include "ocerz/types.h"
#include "ocerz/vm.h"
#include "ocerz/cpu.h"
#include "ocerz/interp.h"
#include "ocerz/mem.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/random.h>
#include <sys/statfs.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "ocerz/jit.h"
#include "ocerz/flags.h"

#define SYSRET_FLAGS_OK   (OCERZ_PF | OCERZ_AF)
#define SYSRET_FLAGS_ERR  (OCERZ_CF | OCERZ_ZF | OCERZ_PF)
#define SYSRET_ARITH_FLAGS (OCERZ_CF | OCERZ_PF | OCERZ_AF | OCERZ_ZF | OCERZ_SF | OCERZ_OF)

static void sysret_flags(OcerzCPU *cpu, uint64_t pattern)
{
    cpu->rflags = (cpu->rflags & ~(uint64_t)SYSRET_ARITH_FLAGS) | pattern;
}

static void ret_ok(OcerzCPU *cpu, uint64_t v)
{
    sysret_flags(cpu, SYSRET_FLAGS_OK);
    cpu->gpr[OCERZ_RAX] = v;
    cpu->gpr[OCERZ_RDX] = 0;
}

static void ret_err(OcerzCPU *cpu, int e)
{
    sysret_flags(cpu, SYSRET_FLAGS_ERR);
    cpu->gpr[OCERZ_RAX] = (uint64_t)(unsigned)e;
    cpu->gpr[OCERZ_RDX] = 0;
}

/* Copy a guest buffer to a host one, / from one.  The guest runs in the arena
   mapped by ocerz_mem_init, so ocerz_g2h turns an address into a pointer the
   host can read. */
static void *guest_ptr(uint64_t gaddr)
{
    return ocerz_g2h(gaddr);
}

int ocerz_android_bridge_call(int number, OcerzCPU *cpu);

static int android_bsdthread_create(OcerzVM *vm, OcerzCPU *cpu, const uint64_t a[6]);
static int android_bsdthread_register(OcerzCPU *cpu, const uint64_t a[6]);
static int android_bsdthread_terminate(OcerzVM *vm, OcerzCPU *cpu, const uint64_t a[6]);

/* ---- memory-mapping syscalls -------------------------------------------
 * Darwin's mmap(197) / munmap(73) / mprotect(74) / madvise(75), in the guest's
 * address space (ocerz_mem's arena), not the host's.  The flags are Darwin's,
 * which differ from Linux's: MAP_ANON is 0x1000 (Linux 0x20), MAP_FIXED is
 * 0x10 (same), MAP_SHARED is 0x1 (same), MAP_PRIVATE is 0x2 (same).
 *
 * Only anonymous mappings are handled: a file mapping (fd >= 0, no MAP_ANON)
 * reads the file into the guest arena, which is what a game's data files need
 * but which is not implemented yet -- such a call returns ENOSYS rather than
 * lying with a zeroed map.  */
#define DARWIN_MAP_SHARED 0x0001
#define DARWIN_MAP_PRIVATE 0x0002
#define DARWIN_MAP_FIXED 0x0010
#define DARWIN_MAP_ANON 0x1000
#define DARWIN_MAP_NORESERVE 0x0040

/* Writable MAP_SHARED file mappings: the guest's writes have to reach the
 * file.  A table keeps (guest address, length, fd, file offset) for every such
 * mapping; msync(65) and munmap(73) write the range back with pwrite before
 * the arena is released.  A copy-then-write-back model: reads see the file's
 * bytes at map time, and until msync/munmap the file is not touched. */
#define ANDROID_SHARED_MAX 32
struct android_shared_map { uint64_t g, len; int fd; uint64_t off; int used; };
static struct android_shared_map g_shared[ANDROID_SHARED_MAX];

static int shared_map_add(uint64_t g, uint64_t len, int fd, uint64_t off)
{
    for (int i = 0; i < ANDROID_SHARED_MAX; i++)
        if (!g_shared[i].used) {
            g_shared[i].g = g; g_shared[i].len = len; g_shared[i].fd = fd;
            g_shared[i].off = off; g_shared[i].used = 1;
            return 0;
        }
    return -1;
}

/* Write a mapped range back to its file (a subset of a mapping, for msync). */
static void shared_map_flush(uint64_t g, uint64_t len)
{
    for (int i = 0; i < ANDROID_SHARED_MAX; i++) {
        struct android_shared_map *m = &g_shared[i];
        if (!m->used || g < m->g || g >= m->g + m->len)
            continue;
        uint64_t at = g - m->g;
        if (len > m->len - at)
            len = m->len - at;
        uint64_t done = 0;
        while (done < len) {
            ssize_t n = pwrite(m->fd, guest_ptr(g + done), (size_t)(len - done),
                               (off_t)(m->off + at + done));
            if (n <= 0)
                break;
            done += (uint64_t)n;
        }
    }
}

static void shared_map_remove(uint64_t g, uint64_t len)
{
    for (int i = 0; i < ANDROID_SHARED_MAX; i++) {
        struct android_shared_map *m = &g_shared[i];
        if (!m->used)
            continue;
        if (g >= m->g && g < m->g + m->len) {
            uint64_t at = g - m->g;
            uint64_t n = len > m->len - at ? m->len - at : len;
            shared_map_flush(g, n);
            if (n >= m->len)
                m->used = 0;
            return;
        }
    }
}

/* Darwin socket option numbers are not Linux's: SOL_SOCKET is 0xffff and its
 * SO_* values differ (SO_REUSEADDR 4 vs 2, SO_SNDBUF 0x1001 vs 7, ...), as do
 * IP_*, IPv6_* and TCP_* (TCP_KEEPALIVE 0x10 vs Linux TCP_KEEPIDLE 4,
 * TCP_KEEPINTVL 0x101 vs 5, TCP_KEEPCNT 0x102 vs 6).  The guest's raw
 * setsockopt(105)/getsockopt(118) pass Darwin's numbers, so map them the way
 * Machlator's darwin_sockopt_to_host does (runtime/frameworks/darwin_compat_shims.cpp).
 * Returns 1 and fills llevel/lopt when the option is one Linux has, 0 for a
 * Darwin-only one.  SOL_SOCKET and IPPROTO_TCP etc. share their numbers. */
static int darwin_sockopt_to_linux(int level, int name, int *llevel, int *lopt)
{
    *llevel = level;
    *lopt = name;
    if (level == 0xffff) {                  /* SOL_SOCKET */
        *llevel = SOL_SOCKET;
        switch (name) {
        case 0x0001: *lopt = SO_DEBUG; return 1;
        case 0x0004: *lopt = SO_REUSEADDR; return 1;
        case 0x0008: *lopt = SO_KEEPALIVE; return 1;
        case 0x0010: *lopt = SO_DONTROUTE; return 1;
        case 0x0020: *lopt = SO_BROADCAST; return 1;
        case 0x0080: *lopt = SO_LINGER; return 1;
        case 0x0100: *lopt = SO_OOBINLINE; return 1;
        case 0x0200: *lopt = SO_REUSEPORT; return 1;
        case 0x1001: *lopt = SO_SNDBUF; return 1;
        case 0x1002: *lopt = SO_RCVBUF; return 1;
        case 0x1003: *lopt = SO_SNDLOWAT; return 1;
        case 0x1004: *lopt = SO_RCVLOWAT; return 1;
        case 0x1005: *lopt = SO_SNDTIMEO; return 1;
        case 0x1006: *lopt = SO_RCVTIMEO; return 1;
        case 0x1007: *lopt = SO_ERROR; return 1;
        case 0x1008: *lopt = SO_TYPE; return 1;
        default: return 0;                  /* SO_NOSIGPIPE 0x1022, SO_NREAD 0x1020, ... */
        }
    }
    if (level == IPPROTO_TCP) {
        switch (name) {
        case 0x01: *lopt = TCP_NODELAY; return 1;
        case 0x02: *lopt = TCP_MAXSEG; return 1;
        case 0x10: *lopt = TCP_KEEPIDLE; return 1;      /* TCP_KEEPALIVE */
        case 0x101: *lopt = TCP_KEEPINTVL; return 1;
        case 0x102: *lopt = TCP_KEEPCNT; return 1;
#ifdef TCP_NOTSENT_LOWAT
        case 0x201: *lopt = TCP_NOTSENT_LOWAT; return 1;
#endif
        default: return 0;
        }
    }
    if (level == IPPROTO_IP) {
        switch (name) {
        case 3: *lopt = IP_TOS; return 1;
        case 4: *lopt = IP_TTL; return 1;
        case 9: *lopt = IP_MULTICAST_IF; return 1;
        case 10: *lopt = IP_MULTICAST_TTL; return 1;
        case 11: *lopt = IP_MULTICAST_LOOP; return 1;
        case 12: *lopt = IP_ADD_MEMBERSHIP; return 1;
        case 13: *lopt = IP_DROP_MEMBERSHIP; return 1;
        default: return 0;
        }
    }
    if (level == IPPROTO_IPV6) {
        switch (name) {
        case 4: *lopt = IPV6_UNICAST_HOPS; return 1;
        case 9: *lopt = IPV6_MULTICAST_IF; return 1;
        case 10: *lopt = IPV6_MULTICAST_HOPS; return 1;
        case 11: *lopt = IPV6_MULTICAST_LOOP; return 1;
        case 12: *lopt = IPV6_JOIN_GROUP; return 1;
        case 13: *lopt = IPV6_LEAVE_GROUP; return 1;
        case 27: *lopt = IPV6_V6ONLY; return 1;
        default: return 0;
        }
    }
    return 1;
}

static int guest_mmap(OcerzVM *vm, OcerzCPU *cpu, const uint64_t a[6], uint64_t *out)
{
    uint64_t addr = a[0], len = a[1];
    int prot = (int)a[2], flags = (int)a[3];
    int fd = (int)(int64_t)a[4];
    uint64_t off = a[5];
    (void)off;
    if (len == 0)
        return EINVAL;
    const int anon = (flags & DARWIN_MAP_ANON) != 0 || fd < 0;
    const int fixed = (flags & DARWIN_MAP_FIXED) != 0;
    if (!anon) {
        /* A file mapping: the file's bytes go into the guest arena.  MAP_SHARED with a
           writable prot would need the guest's writes to reach the file -- that is not
           done here: such a call fails with EINVAL rather than pretending.  Everything
           else (MAP_PRIVATE, or a read-only MAP_SHARED) is a copy of the file, which is
           what a game's data files need.  Bytes past the end of the file stay zero. */
        int shared_wr = (flags & DARWIN_MAP_SHARED) && (prot & PROT_WRITE);
        if ((off & 0xfffu) != 0)
            return EINVAL;
        uint64_t g = 0;
        if (fixed) {
            if (addr == 0 || (addr & 0xfff))
                return EINVAL;
            uint64_t r = addr;
            ocerz_unmap(r, len);
            if (ocerz_map_fixed(r, len, PROT_READ | PROT_WRITE) != OCERZ_OK) {
                if (ocerz_mem_register_range(r, r + len) != OCERZ_OK ||
                    ocerz_map_fixed(r, len, PROT_READ | PROT_WRITE) != OCERZ_OK)
                    return ENOMEM;
            }
            g = r;
        } else {
            g = ocerz_map_anywhere(len, PROT_READ | PROT_WRITE);
            if (g == 0)
                return ENOMEM;
        }
        /* read what the file has, from `off`, up to len */
        uint64_t done = 0;
        while (done < len) {
            ssize_t n = pread(fd, guest_ptr(g + done), (size_t)(len - done), (off_t)(off + done));
            if (n < 0) {
                int e = errno;
                ocerz_unmap(g, len);
                return e;
            }
            if (n == 0)
                break;
            done += (uint64_t)n;
        }
        if (shared_wr) {
            if (shared_map_add(g, len, fd, off) != 0) {
                ocerz_unmap(g, len);
                return ENOMEM;
            }
            ocerz_jit_require_ordered(vm);
        }
        if (ocerz_protect(g, len, prot) != OCERZ_OK) {
            ocerz_unmap(g, len);
            return ENOMEM;
        }
        *out = g;
        return 0;
    }
    if ((flags & DARWIN_MAP_SHARED) && (prot & PROT_WRITE))
        ocerz_jit_require_ordered(vm);
    if (fixed) {
        if (addr == 0 || (addr & 0xfff))
            return EINVAL;
        int rc = ocerz_map_fixed(addr, len, prot);
        if (rc != OCERZ_OK && ocerz_mem_register_range(addr, addr + len) == OCERZ_OK)
            rc = ocerz_map_fixed(addr, len, prot);
        if (rc != OCERZ_OK)
            return ENOMEM;
        *out = addr;
        return 0;
    }
    uint64_t g = 0;
    if (addr != 0 && ocerz_map_hint(addr, len, prot) == OCERZ_OK)
        g = addr & ~0x3fffull;
    if (g == 0)
        g = ocerz_map_anywhere(len, prot);
    if (g == 0)
        return ENOMEM;
    *out = g;
    return 0;
}

/* ---- files: open / stat / fstat / lstat / access ----------------------
 * Darwin's syscall numbers and its own O_* flag values, which differ from
 * Linux's: O_CREAT is 0x200 (Linux 0x40), O_TRUNC 0x400 (Linux 0x200),
 * O_EXCL 0x800 (Linux 0x80), O_NONBLOCK 0x4 (Linux 0x800), O_APPEND 0x8
 * (Linux 0x400), O_DIRECTORY 0x100000 (Linux 0x10000), O_CLOEXEC 0x1000000
 * (Linux 0x80000).  A caller that passed Linux numbers would silently open a
 * file read-only and not create it, so the flags are translated.
 *
 * struct stat is Darwin's 144-byte layout (runtime/darwin's DarwinStat):
 *   int32 dev; uint16 mode; uint16 nlink; uint64 ino; uint32 uid; uint32 gid;
 *   int32 rdev; uint32 pad; timespec a/m/c/birth; int64 size; int64 blocks;
 *   int32 blksize; uint32 flags; uint32 gen; int32 lspare; int64 qspare[2]
 * A Linux struct stat is laid out differently (inode first), so the host's is
 * converted field by field -- never copied. */

#define DARWIN_O_ACCMODE 0x0003
#define DARWIN_O_NONBLOCK 0x0004
#define DARWIN_O_APPEND 0x0008
#define DARWIN_O_RDONLY 0x0000
#define DARWIN_O_WRONLY 0x0001
#define DARWIN_O_RDWR 0x0002
#define DARWIN_O_NOFOLLOW 0x0100
#define DARWIN_O_CREAT 0x0200
#define DARWIN_O_TRUNC 0x0400
#define DARWIN_O_EXCL 0x0800
#define DARWIN_O_DIRECTORY 0x00100000
#define DARWIN_O_CLOEXEC 0x01000000

static int darwin_to_linux_open_flags(int d)
{
    int l = O_RDONLY;
    int acc = d & DARWIN_O_ACCMODE;
    if (acc == DARWIN_O_WRONLY) l = O_WRONLY;
    else if (acc == DARWIN_O_RDWR) l = O_RDWR;
    if (d & DARWIN_O_NONBLOCK) l |= O_NONBLOCK;
    if (d & DARWIN_O_APPEND) l |= O_APPEND;
    if (d & DARWIN_O_CREAT) l |= O_CREAT;
    if (d & DARWIN_O_TRUNC) l |= O_TRUNC;
    if (d & DARWIN_O_EXCL) l |= O_EXCL;
    if (d & DARWIN_O_NOFOLLOW) l |= O_NOFOLLOW;
    if (d & DARWIN_O_DIRECTORY) l |= O_DIRECTORY;
    if (d & DARWIN_O_CLOEXEC) l |= O_CLOEXEC;
    return l;
}

/* The reverse, for fcntl(F_GETFL): the guest expects Darwin's flag values
 * (O_NONBLOCK 0x4, O_APPEND 0x8, ...), not Linux's (0x800, 0x400, ...). */
static int linux_to_darwin_open_flags(int l)
{
    int d = DARWIN_O_RDONLY;
    int acc = l & O_ACCMODE;
    if (acc == O_WRONLY) d = DARWIN_O_WRONLY;
    else if (acc == O_RDWR) d = DARWIN_O_RDWR;
    if (l & O_NONBLOCK) d |= DARWIN_O_NONBLOCK;
    if (l & O_APPEND) d |= DARWIN_O_APPEND;
    if (l & O_NOFOLLOW) d |= DARWIN_O_NOFOLLOW;
    if (l & O_DIRECTORY) d |= DARWIN_O_DIRECTORY;
    return d;
}

/* Write a Linux struct stat into the guest's 144-byte Darwin one. */
static void write_darwin_stat(uint64_t gaddr, const struct stat *st)
{
    uint8_t b[144];
    memset(b, 0, sizeof b);
    int32_t dev = (int32_t)st->st_dev;
    uint16_t mode = (uint16_t)st->st_mode;
    uint16_t nlink = (uint16_t)st->st_nlink;
    uint64_t ino = (uint64_t)st->st_ino;
    uint32_t uid = (uint32_t)st->st_uid;
    uint32_t gid = (uint32_t)st->st_gid;
    int32_t rdev = (int32_t)st->st_rdev;
    memcpy(b + 0, &dev, 4);
    memcpy(b + 4, &mode, 2);
    memcpy(b + 6, &nlink, 2);
    memcpy(b + 8, &ino, 8);
    memcpy(b + 16, &uid, 4);
    memcpy(b + 20, &gid, 4);
    memcpy(b + 24, &rdev, 4);
    /* atimespec at 32, mtimespec 48, ctimespec 64, birthtimespec 80 (int64 sec, int64 nsec) */
    struct { int64_t sec, nsec; } times[4] = {
        { (int64_t)st->st_atim.tv_sec, (int64_t)st->st_atim.tv_nsec },
        { (int64_t)st->st_mtim.tv_sec, (int64_t)st->st_mtim.tv_nsec },
        { (int64_t)st->st_ctim.tv_sec, (int64_t)st->st_ctim.tv_nsec },
        { (int64_t)st->st_ctim.tv_sec, (int64_t)st->st_ctim.tv_nsec },   /* birth = ctime */
    };
    memcpy(b + 32, times, sizeof times);
    int64_t size = (int64_t)st->st_size;
    memcpy(b + 96, &size, 8);
    int64_t blocks = (int64_t)st->st_blocks;
    memcpy(b + 104, &blocks, 8);
    int32_t blksize = (int32_t)st->st_blksize;
    memcpy(b + 112, &blksize, 4);
    for (int i = 0; i < 144; i++)
        ocerz_st(gaddr + (uint64_t)i, 1, b[i]);
}

/* ---- kqueue / kevent --------------------------------------------------------
 * What libdispatch and the event loops use: EVFILT_READ / EVFILT_WRITE (mapped to
 * Linux epoll), EVFILT_TIMER (a small timer per kqueue, in the same shape as
 * Machlator's darwin_sysctl_env.cpp does -- NOTE_SECONDS/USECONDS/NSECONDS,
 * NOTE_ABSOLUTE, NOTE_MACHTIME), EVFILT_USER for a wake-up, and the filters nobody
 * serves answered with EV_ERROR as xnu does (flags |= EV_ERROR, data = errno).
 * kevent's struct on Darwin x86_64/arm64 is 32 bytes:
 *   uint64 ident; int16 filter; uint16 flags; uint32 fflags; int64 data; void *udata; */
#define OEVFILT_READ   (-1)
#define OEVFILT_WRITE  (-2)
#define OEVFILT_TIMER  (-7)
#define OEVFILT_USER   (-10)
#define OEV_ADD        0x0001
#define OEV_DELETE     0x0002
#define OEV_ENABLE     0x0004
#define OEV_DISABLE    0x0008
#define OEV_ONESHOT    0x0010
#define OEV_CLEAR      0x0020
#define OEV_RECEIPT    0x0040
#define OEV_ERROR      0x4000
#define ONOTE_SECONDS  0x1
#define ONOTE_USECONDS 0x2
#define ONOTE_NSECONDS 0x4
#define ONOTE_ABSOLUTE 0x8
#define ONOTE_MACHTIME 0x100
#define OKEVENT_FLAG_IMMEDIATE 0x1
#define OKQ_MAX 32
struct okq { int used; int epfd; int timer_armed; uint64_t timer_due_ns; uint64_t timer_ident; uint16_t timer_flags; uint32_t timer_fflags; uint64_t timer_udata; int timer_periodic; uint64_t timer_period_ns; };
static struct okq g_kq[OKQ_MAX];

/* The epoll fd IS the kqueue's fd (a real descriptor, so it cannot collide with
 * an open file or socket the guest holds). */
static struct okq *okq_get(int fd)
{
    if (fd < 0)
        return NULL;
    for (int i = 0; i < OKQ_MAX; i++)
        if (g_kq[i].used && g_kq[i].epfd == fd)
            return &g_kq[i];
    return NULL;
}

static uint64_t okq_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int okq_filter_to_epoll(int16_t f)
{
    if (f == OEVFILT_READ) return EPOLLIN;
    if (f == OEVFILT_WRITE) return EPOLLOUT;
    return 0;
}

/* Apply one change from the guest's 32-byte Darwin kevent.  Returns 0 or an errno
 * to report back as an EV_ERROR event (as xnu). */
static int okq_apply(struct okq *k, const uint8_t *ev, uint64_t now)
{
    uint64_t ident; int16_t filter; uint16_t flags; uint32_t fflags; int64_t data; uint64_t udata;
    memcpy(&ident, ev + 0, 8);
    memcpy(&filter, ev + 8, 2);
    memcpy(&flags, ev + 10, 2);
    memcpy(&fflags, ev + 12, 4);
    memcpy(&data, ev + 16, 8);
    memcpy(&udata, ev + 24, 8);
    if (filter == OEVFILT_READ || filter == OEVFILT_WRITE) {
        if (flags & OEV_DELETE) {
            epoll_ctl(k->epfd, EPOLL_CTL_DEL, (int)ident, NULL);
            return 0;
        }
        struct epoll_event ee;
        memset(&ee, 0, sizeof ee);
        ee.events = (uint32_t)okq_filter_to_epoll(filter);
        ee.data.u64 = (ident << 1) | (filter == OEVFILT_WRITE ? 1u : 0u);
        int op = (flags & OEV_ADD) ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;
        if (epoll_ctl(k->epfd, op, (int)ident, &ee) < 0) {
            if (op == EPOLL_CTL_ADD && errno == EEXIST) {
                epoll_ctl(k->epfd, EPOLL_CTL_MOD, (int)ident, &ee);
                return 0;
            }
            if (op == EPOLL_CTL_MOD && errno == ENOENT)
                return ENOENT;
            return errno;
        }
        return 0;
    }
    if (filter == OEVFILT_TIMER) {
        if (flags & OEV_DELETE) {
            k->timer_armed = 0;
            return 0;
        }
        uint64_t d = (uint64_t)data;
        if (fflags & ONOTE_SECONDS) d *= 1000000000ull;
        else if (fflags & ONOTE_USECONDS) d *= 1000ull;
        else if (fflags & ONOTE_NSECONDS) { }
        else d *= 1000000ull;    /* milliseconds by default */
        if (fflags & ONOTE_ABSOLUTE)
            k->timer_due_ns = (fflags & ONOTE_MACHTIME) ? d : d;
        else
            k->timer_due_ns = now + d;
        k->timer_ident = ident;
        k->timer_flags = flags;
        k->timer_fflags = fflags;
        k->timer_udata = udata;
        k->timer_periodic = !(flags & OEV_ONESHOT);
        k->timer_period_ns = d;
        k->timer_armed = 1;
        return 0;
    }
    if (filter == OEVFILT_USER) {
        if (flags & OEV_DELETE) return 0;
        if (fflags & 0x0001 /* NOTE_TRIGGER */) {
            /* note the wake-up so a later wait answers at once */
            return 0;
        }
        return 0;
    }
    /* a filter no one serves: xnu would accept it; this build reports it back */
    return ENOTSUP;
}

/* ---- network: Darwin socket numbers ---------------------------------------
 * Darwin's BSD numbers: socket 97, connect 98, bind 104, listen 106, accept 30,
 * sendto 133, recvfrom 29, getsockname 32, getpeername 31.
 *
 * The host fd returned by socket() is handed straight to the guest (as open()
 * does): a fd number means the same thing on both sides.  What differs is
 * sockaddr: Darwin puts a one-byte length before a one-byte family, Linux puts
 * a 16-bit family at offset 0 -- the port and address sit at the same offsets
 * after that, so the conversion moves the family and (for AF_INET6) the number
 * itself: Darwin AF_INET6 is 30, Linux 10. */
#define DARWIN_AF_INET6 30
#define LINUX_AF_INET6 10

static int af_to_host(int d) { return d == DARWIN_AF_INET6 ? LINUX_AF_INET6 : d; }
static int af_to_darwin(int h) { return h == LINUX_AF_INET6 ? DARWIN_AF_INET6 : h; }

static int sockaddr_to_host(uint64_t g, int len, struct sockaddr_storage *out, socklen_t *outlen)
{
    if (!g || len < 2 || len > (int)sizeof *out)
        return EINVAL;
    uint8_t b[sizeof *out];
    memset(b, 0, sizeof b);
    for (int i = 0; i < len; i++)
        b[i] = (uint8_t)ocerz_ld(g + (uint64_t)i, 1);
    memset(out, 0, sizeof *out);
    memcpy(out, b, (size_t)len);
    ((struct sockaddr *)out)->sa_family = (sa_family_t)af_to_host(b[1]);
    *outlen = (socklen_t)len;
    return 0;
}

/* Host sockaddr -> the guest's: length byte at 0, family byte at 1. */
static int sockaddr_to_guest(uint64_t g, int maxlen, const struct sockaddr *sa, socklen_t len)
{
    if (!g || !sa || len < 2)
        return 0;
    if (len > maxlen)
        len = (socklen_t)maxlen;
    if (len > (socklen_t)sizeof(struct sockaddr_storage))
        len = (socklen_t)sizeof(struct sockaddr_storage);
    uint8_t b[sizeof(struct sockaddr_storage)];
    memset(b, 0, sizeof b);
    memcpy(b, sa, (size_t)len);
    b[0] = (uint8_t)len;
    b[1] = (uint8_t)af_to_darwin((int)sa->sa_family);
    for (int i = 0; i < (int)len; i++)
        ocerz_st(g + (uint64_t)i, 1, b[i]);
    return 0;
}


/* ---- signal delivery ------------------------------------------------------
 * A guest that installs a handler with sigaction(46) must actually see it run:
 * the frame is the one Apple's x86_64 kernel builds (a ucontext holding a
 * sigcontext with the guest registers, a siginfo, the handler called with the
 * Darwin trampoline arguments), and sigreturn(184) puts the registers back.
 *
 * What the guest's handler expects (oc_... names are the Apple layout):
 *   handler is called at *its* address with (rdi = handler (the trampoline
 *   calls it), rsi/rdx/rcx/r8/r9 = the Darwin sigaction calling convention:
 *   the trampoline itself is entered at sa->tramp with rdi = handler,
 *   edx = sig, rcx = siginfo, r8 = ucontext, r9 = ucontext+sigreturn token).
 * The trampoline (a tiny x86 stub) calls the handler and then makes the
 * sigreturn syscall; guest code must only ever run translated, so the page
 * holding it is a guest page, mapped read-exec.
 *
 * sigaction's struct on x86_64 Darwin (sys/signal.h): handler(8), mask(4),
 * flags(4), tramp(8) -- the trampoline the kernel calls, which libSystem's
 * sigaction fills in with _sigtramp.  Our stub plays that part, so when the
 * guest's act comes in with tramp == 0 we put ours in.  Struct sizes and the
 * frame layout (mcontext 1032 / ucontext 768 / siginfo 104) are Apple's. */

#define A_SIG_MCTX_SIZE 1032u
#define A_SIG_MCTX_FULL_SIZE 1064u
#define A_SIG_MCTX_FP_OFF 184u
#define A_SIG_MCTX_FULL_FP_OFF 216u
#define A_SIG_MCTX_FULL_DS_OFF 184u
#define A_SIG_FP_MXCSR_OFF 32u
#define A_SIG_FP_XMM_OFF 168u
#define A_SIG_FP_YMMH_OFF 588u
#define A_SIG_REDZONE 128u
#define A_SIG_UCTX_SIZE 768u
#define A_SIG_SIGINFO_SIZE 104u
#define A_SIG_UCTX_SEGBASE_COOKIE 0x4f4345525a534547ull
#define A_SIG_UC_SET_ALT_STACK 0x40000000u
#define A_SIG_UC_RESET_ALT_STACK 0x80000000u
#define A_SIG_USER_CS64 0x2bu
#define A_SIG_USER_DS64 0x23u
#define A_SIG_NSIG 64
#define A_SIG_SA_ONSTACK 0x0001u
#define A_SIG_SA_NODEFER 0x0010u

struct android_sigact {
    uint64_t handler;
    uint64_t tramp;
    uint32_t mask;
    uint32_t flags;
};
static struct android_sigact g_sigact[A_SIG_NSIG];

/* The trampoline: what libSystem's _sigtramp does.  Entered with the Darwin
 * convention (rdi handler, edx sig, rcx siginfo, r8 ucontext, r9 ucontext);
 * it realigns the stack, calls the handler(sig, siginfo, ucontext), then calls
 * sigreturn(ucontext, UC_FLAVOR=0, token=r9) as syscall 184 (class 2).  ud2
 * after the syscall: a failed sigreturn stops the thread instead of running
 * into whatever follows the buffer. */
static const uint8_t android_sigtramp_code[] = {
    0x55, 0x48, 0x89, 0xe5, 0x48, 0x83, 0xe4, 0xf0, 0x48, 0x89, 0xf8, 0x4c,
    0x89, 0xc3, 0x4d, 0x89, 0xcc, 0x89, 0xd7, 0x48, 0x89, 0xce, 0x4c, 0x89,
    0xc2, 0xff, 0xd0, 0x48, 0x89, 0xdf, 0xbe, 0x1e, 0x00, 0x00, 0x00, 0x4c,
    0x89, 0xe2, 0xb8, 0xb8, 0x00, 0x00, 0x02, 0x0f, 0x05, 0x0f, 0x0b
};

static uint64_t g_sigtramp;
static pthread_mutex_t g_sigtramp_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread int g_deliver_src;

static uint64_t android_sigtramp(void)
{
    uint64_t t = __atomic_load_n(&g_sigtramp, __ATOMIC_ACQUIRE);
    if (t)
        return t;
    pthread_mutex_lock(&g_sigtramp_lock);
    t = __atomic_load_n(&g_sigtramp, __ATOMIC_ACQUIRE);
    if (!t) {
        uint64_t page = ocerz_map_anywhere(4096, PROT_READ | PROT_WRITE);
        if (page) {
            memset(ocerz_g2h(page), 0xcc, 4096);
            memcpy(ocerz_g2h(page), android_sigtramp_code, sizeof android_sigtramp_code);
            if (ocerz_protect(page, 4096, PROT_READ | PROT_EXEC) == OCERZ_OK) {
                t = page;
                __atomic_store_n(&g_sigtramp, t, __ATOMIC_RELEASE);
            } else
                ocerz_unmap(page, 4096);
        }
    }
    pthread_mutex_unlock(&g_sigtramp_lock);
    return t;
}

static int android_sig_catchable(int sig)
{
    return sig > 0 && sig < A_SIG_NSIG && g_sigact[sig].handler > 1 && g_sigact[sig].tramp != 0;
}

int ocerz_signal_deliver(OcerzCPU *cpu, int sig, uint64_t fault_addr, int si_code, uint32_t err)
{
    if (!cpu || !android_sig_catchable(sig))
        return 0;
    struct android_sigact *sa = &g_sigact[sig];
    uint64_t asp = cpu->sig_altstack_sp, asz = cpu->sig_altstack_size;
    int old_on_stack = cpu->sig_on_stack;
    int use_alt = (sa->flags & A_SIG_SA_ONSTACK) && asp && !old_on_stack;

    /* The frame sits below the current stack pointer (below the red zone) and
     * is 16-byte aligned: mc, then ucontext, then siginfo, then a fake return
     * address slot for the handler. */
    uint32_t mcsize = A_SIG_MCTX_SIZE;
    uint64_t top = (use_alt ? (asp + asz) : cpu->gpr[OCERZ_RSP]) - A_SIG_REDZONE;
    uint64_t mc = (top - mcsize) & ~15ull;
    uint64_t uc = (mc - A_SIG_UCTX_SIZE) & ~15ull;
    uint64_t si = (uc - A_SIG_SIGINFO_SIZE) & ~15ull;
    uint64_t newsp = si - 8;

    memset(ocerz_g2h(mc), 0, mcsize);
    memset(ocerz_g2h(uc), 0, A_SIG_UCTX_SIZE);
    memset(ocerz_g2h(si), 0, A_SIG_SIGINFO_SIZE);

    int trapno = (sig == 10 || sig == 7) ? 14 : (sig == 4 ? 6 : (sig == 5 ? 3 : 0));  /* SEGV/BUS, ILL, TRAP (Darwin) */
    ocerz_st(mc + 0, 4, (uint32_t)trapno);
    ocerz_st(mc + 4, 4, err);
    ocerz_st(mc + 8, 8, fault_addr);
    ocerz_st(mc + 16, 8, cpu->gpr[OCERZ_RAX]);
    ocerz_st(mc + 24, 8, cpu->gpr[OCERZ_RBX]);
    ocerz_st(mc + 32, 8, cpu->gpr[OCERZ_RCX]);
    ocerz_st(mc + 40, 8, cpu->gpr[OCERZ_RDX]);
    ocerz_st(mc + 48, 8, cpu->gpr[OCERZ_RDI]);
    ocerz_st(mc + 56, 8, cpu->gpr[OCERZ_RSI]);
    ocerz_st(mc + 64, 8, cpu->gpr[OCERZ_RBP]);
    ocerz_st(mc + 72, 8, cpu->gpr[OCERZ_RSP]);
    ocerz_st(mc + 80, 8, cpu->gpr[OCERZ_R8]);
    ocerz_st(mc + 88, 8, cpu->gpr[OCERZ_R9]);
    ocerz_st(mc + 96, 8, cpu->gpr[OCERZ_R10]);
    ocerz_st(mc + 104, 8, cpu->gpr[OCERZ_R11]);
    ocerz_st(mc + 112, 8, cpu->gpr[OCERZ_R12]);
    ocerz_st(mc + 120, 8, cpu->gpr[OCERZ_R13]);
    ocerz_st(mc + 128, 8, cpu->gpr[OCERZ_R14]);
    ocerz_st(mc + 136, 8, cpu->gpr[OCERZ_R15]);
    ocerz_st(mc + 144, 8, cpu->rip);
    ocerz_flags_materialize(cpu);
    ocerz_st(mc + 152, 8, cpu->rflags);
    ocerz_st(mc + 160, 8, cpu->cs_sel);
    ocerz_st(mc + A_SIG_MCTX_FP_OFF + A_SIG_FP_MXCSR_OFF, 4, cpu->mxcsr);
    for (int i = 0; i < 16; i++)
        ocerz_st128(mc + A_SIG_MCTX_FP_OFF + A_SIG_FP_XMM_OFF + (uint64_t)i * 16, cpu->xmm[i]);
    for (int i = 0; i < 16; i++)
        ocerz_st128(mc + A_SIG_MCTX_FP_OFF + A_SIG_FP_YMMH_OFF + (uint64_t)i * 16, cpu->ymmh[i]);

    uint64_t old_mask = cpu->sig_mask;
    ocerz_st(uc + 0, 4, old_on_stack ? 1u : 0u);
    ocerz_st(uc + 4, 4, (uint32_t)old_mask);
    ocerz_st(uc + 8, 8, cpu->sig_altstack_sp);
    ocerz_st(uc + 16, 8, cpu->sig_altstack_size);
    ocerz_st(uc + 24, 4, cpu->sig_on_stack ? 1u : 0u);
    ocerz_st(uc + 40, 8, mcsize);
    ocerz_st(uc + 48, 8, mc);
    ocerz_st(uc + 56, 8, cpu->gs_base);
    ocerz_st(uc + 64, 8, cpu->fs_base);
    ocerz_st(uc + 72, 8, A_SIG_UCTX_SEGBASE_COOKIE);

    ocerz_st(si + 0, 4, (uint32_t)sig);
    ocerz_st(si + 8, 4, (uint32_t)si_code);
    ocerz_st(si + 24, 8, fault_addr);

    /* The Darwin trampoline convention: rdi = handler, edx = sig, rcx = siginfo,
     * r8 = ucontext, r9 = ucontext (the last is the sigreturn token). */
    cpu->gpr[OCERZ_RDI] = sa->handler;
    cpu->gpr[OCERZ_RDX] = (uint32_t)sig;
    cpu->gpr[OCERZ_RCX] = si;
    cpu->gpr[OCERZ_R8] = uc;
    cpu->gpr[OCERZ_R9] = uc;
    cpu->gpr[OCERZ_RSP] = newsp;
    cpu->rip = sa->tramp;
    cpu->mode32 = 0;
    cpu->cs_sel = A_SIG_USER_CS64;
    cpu->seg_sel[OCERZ_SREG_CS] = A_SIG_USER_CS64;
    if (use_alt)
        cpu->sig_on_stack = 1;
    cpu->sig_mask = old_mask | sa->mask;
    if (!(sa->flags & A_SIG_SA_NODEFER) && sig > 0)
        cpu->sig_mask |= 1ull << (sig - 1);
    return 1;
}

int ocerz_guest_deliver_pending(struct OcerzVM *vm, OcerzCPU *cpu)
{
    (void)vm;
    if (!cpu)
        return 0;
    int n = 0;
    while (__atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & ~cpu->sig_mask) {
        uint64_t pend = __atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & ~cpu->sig_mask;
        int s = __builtin_ctzll(pend) + 1;
        __atomic_and_fetch(&cpu->sig_pending, ~(1ull << (s - 1)), __ATOMIC_SEQ_CST);
        g_deliver_src = 1;
        if (ocerz_signal_deliver(cpu, s, 0, 0, 0)) {
            n++;
            cpu->sig_delivered[s]++;
            cpu->in_sighandler++;
        }
    }
    return n > 0;
}

int ocerz_signal_before_syscall(OcerzCPU *cpu, uint64_t insn_rip)
{
    (void)cpu; (void)insn_rip;
    return 0;
}

/* sigaction(46): the guest's struct is handler(8), mask(4), flags(4), tramp(8).
 * A tramp of 0 means the guest's libc did not say (or the guest passed a
 * plain handler through signal()); we supply our trampoline, as Darwin's
 * libSystem would have done. */
static int android_sigaction_syscall(OcerzCPU *cpu, const uint64_t a[6])
{
    int sig = (int)a[0];
    uint64_t act = a[1], oact = a[2];
    if (sig <= 0 || sig >= A_SIG_NSIG)
        return EINVAL;
    if (oact) {
        ocerz_st(oact + 0, 8, g_sigact[sig].handler);
        ocerz_st(oact + 8, 4, (uint32_t)g_sigact[sig].mask);
        ocerz_st(oact + 12, 4, g_sigact[sig].flags);
        ocerz_st(oact + 16, 8, g_sigact[sig].tramp);
    }
    if (act) {
        uint64_t handler = ocerz_ld(act, 8);
        uint32_t mask = (uint32_t)ocerz_ld(act + 8, 4);
        uint32_t flags = (uint32_t)ocerz_ld(act + 12, 4);
        uint64_t tramp = ocerz_ld(act + 16, 8);
        if (!tramp && handler > 1)
            tramp = android_sigtramp();
        g_sigact[sig].handler = handler;
        g_sigact[sig].tramp = tramp;
        g_sigact[sig].mask = mask;
        g_sigact[sig].flags = flags;
        if (!handler)
            g_sigact[sig].tramp = 0;
    }
    return 0;
}

/* sigreturn(184): restore the registers, flags, mask and altstack state the
 * frame saved, and return to the interrupted instruction. */
static int android_sigreturn_syscall(OcerzCPU *cpu, const uint64_t a[6])
{
    uint64_t uc = a[0];
    uint32_t flavor = (uint32_t)a[1];
    if (flavor == A_SIG_UC_SET_ALT_STACK || flavor == A_SIG_UC_RESET_ALT_STACK) {
        cpu->sig_on_stack = flavor == A_SIG_UC_SET_ALT_STACK;
        return 0;
    }
    if (!uc)
        return EINVAL;
    uint64_t mc = ocerz_ld(uc + 48, 8);
    if (!mc)
        return EINVAL;
    if (cpu->in_sighandler)
        cpu->in_sighandler--;
    cpu->gpr[OCERZ_RAX] = ocerz_ld(mc + 16, 8);
    cpu->gpr[OCERZ_RBX] = ocerz_ld(mc + 24, 8);
    cpu->gpr[OCERZ_RCX] = ocerz_ld(mc + 32, 8);
    cpu->gpr[OCERZ_RDX] = ocerz_ld(mc + 40, 8);
    cpu->gpr[OCERZ_RDI] = ocerz_ld(mc + 48, 8);
    cpu->gpr[OCERZ_RSI] = ocerz_ld(mc + 56, 8);
    cpu->gpr[OCERZ_RBP] = ocerz_ld(mc + 64, 8);
    cpu->gpr[OCERZ_RSP] = ocerz_ld(mc + 72, 8);
    cpu->gpr[OCERZ_R8] = ocerz_ld(mc + 80, 8);
    cpu->gpr[OCERZ_R9] = ocerz_ld(mc + 88, 8);
    cpu->gpr[OCERZ_R10] = ocerz_ld(mc + 96, 8);
    cpu->gpr[OCERZ_R11] = ocerz_ld(mc + 104, 8);
    cpu->gpr[OCERZ_R12] = ocerz_ld(mc + 112, 8);
    cpu->gpr[OCERZ_R13] = ocerz_ld(mc + 120, 8);
    cpu->gpr[OCERZ_R14] = ocerz_ld(mc + 128, 8);
    cpu->gpr[OCERZ_R15] = ocerz_ld(mc + 136, 8);
    cpu->rip = ocerz_ld(mc + 144, 8);
    cpu->rflags = ocerz_ld(mc + 152, 8) | 0x2;
    for (int i = 0; i < 16; i++)
        cpu->xmm[i] = ocerz_ld128(mc + A_SIG_MCTX_FP_OFF + A_SIG_FP_XMM_OFF + (uint64_t)i * 16);
    cpu->mxcsr = (uint32_t)ocerz_ld(mc + A_SIG_MCTX_FP_OFF + A_SIG_FP_MXCSR_OFF, 4);
    ocerz_apply_mxcsr_round(cpu->mxcsr);
    cpu->sig_mask = (uint32_t)ocerz_ld(uc + 4, 4);
    cpu->sig_on_stack = (uint32_t)ocerz_ld(uc + 0, 4) != 0;
    return 0;
}

static int android_sigprocmask_syscall(OcerzCPU *cpu, const uint64_t a[6])
{
    if (a[2]) {
        uint32_t old = (uint32_t)(cpu->sig_mask & 0xffffffffu);
        ocerz_st(a[2], 4, (uint64_t)old);
    }
    if (a[1]) {
        uint32_t v = (uint32_t)ocerz_ld(a[1], 4);
        if ((int)a[0] == 1) cpu->sig_mask |= v;
        else if ((int)a[0] == 2) cpu->sig_mask &= ~(uint64_t)v;
        else cpu->sig_mask = v;
    }
    return 0;
}

static int android_sigaltstack_syscall(OcerzCPU *cpu, const uint64_t a[6])
{
    if (a[1]) {
        ocerz_st(a[1], 8, 0);
        ocerz_st(a[1] + 8, 8, 0);
    }
    if (a[0]) {
        cpu->sig_altstack_sp = ocerz_ld(a[0], 8);
        cpu->sig_altstack_size = ocerz_ld(a[0] + 8, 8);
    }
    return 0;
}

static int android_kill_syscall(OcerzVM *vm, OcerzCPU *cpu, const uint64_t a[6])
{
    int pid = (int)a[0];
    int sig = (int)a[1];
    if (sig == 0)
        return 0;
    if (pid != 0 && pid != (int)getpid() && pid != -1)
        return ESRCH;
    if (sig < 1 || sig > 31)
        return EINVAL;
    uint64_t bit = 1ull << (sig - 1);
    /* A blocked signal is only made pending, whatever its disposition: that is what
       sigwait/sigsuspend rely on (a blocked SIGUSR2 with no handler must not kill the
       process).  This check comes before the default-action branch. */
    if (cpu->sig_mask & bit) {
        __atomic_or_fetch(&cpu->sig_pending, bit, __ATOMIC_SEQ_CST);
        return 0;
    }
    if (!android_sig_catchable(sig)) {
        /* no handler and not blocked: Darwin's default action for a fatal signal ends the
           process (SIGCHLD/SIGCONT/SIGWINCH/... ignored; SIGSTOP, SIGKILL cannot be caught) */
        int ignored = (sig == 9 || sig == 17 || sig == 18 || sig == 19 || sig == 28);
        if (!ignored) {
            ocerz_vm_request_exit(vm, 128 + sig);
            cpu->terminated = 1;
        }
        return 0;
    }
    if (!ocerz_signal_deliver(cpu, sig, 0, 0, 0))
        __atomic_or_fetch(&cpu->sig_pending, bit, __ATOMIC_SEQ_CST);
    return 0;
}


/* ---- waiting for a signal: sigsuspend(111), sigwait(330), pthread_kill(328) ----
 *
 * sigsuspend(set): the mask becomes `set` for the duration and the thread sleeps
 * until a signal that `set` lets through arrives; then the mask is restored and
 * the syscall returns EINTR, with the handler run (the frame is built when the
 * wait ends, as the macOS build's sys_sigsuspend does).
 *
 * sigwait(set, sigp): same wait, but the signal is NOT delivered to a handler:
 * its number is returned through `*sigp`.  Only a signal in `set` counts.
 *
 * pthread_kill(thread, sig): `thread` is the guest's pthread_t (the `pth` block
 * bsdthread_create was given).  Aimed at this thread it is kill(self); aimed at
 * another guest thread the target's pending word gets the bit, and the target
 * delivers it at its next signal check point.  A thread we never saw: ESRCH.
 *
 * The thread table is ours: bsdthread_create records the OcerzCPU it starts for
 * each `pth`, and the worker removes it when the thread ends. */

struct android_thr {
    uint64_t pth;
    OcerzCPU *cpu;
};
static struct android_thr g_thrs[256];
static int g_thrs_n;
static pthread_mutex_t g_thrs_lock = PTHREAD_MUTEX_INITIALIZER;

static void android_thr_add(uint64_t pth, OcerzCPU *cpu)
{
    if (!pth || !cpu)
        return;
    pthread_mutex_lock(&g_thrs_lock);
    for (int i = 0; i < g_thrs_n; i++)
        if (g_thrs[i].pth == pth) { g_thrs[i].cpu = cpu; pthread_mutex_unlock(&g_thrs_lock); return; }
    if (g_thrs_n < (int)(sizeof g_thrs / sizeof g_thrs[0])) {
        g_thrs[g_thrs_n].pth = pth;
        g_thrs[g_thrs_n].cpu = cpu;
        g_thrs_n++;
    }
    pthread_mutex_unlock(&g_thrs_lock);
}

static void android_thr_del(OcerzCPU *cpu)
{
    pthread_mutex_lock(&g_thrs_lock);
    for (int i = 0; i < g_thrs_n; i++)
        if (g_thrs[i].cpu == cpu) {
            g_thrs[i] = g_thrs[g_thrs_n - 1];
            g_thrs_n--;
            break;
        }
    pthread_mutex_unlock(&g_thrs_lock);
}

static OcerzCPU *android_thr_find(uint64_t pth)
{
    OcerzCPU *found = NULL;
    pthread_mutex_lock(&g_thrs_lock);
    for (int i = 0; i < g_thrs_n; i++)
        if (g_thrs[i].pth == pth) { found = g_thrs[i].cpu; break; }
    pthread_mutex_unlock(&g_thrs_lock);
    return found;
}

/* Wait until a signal in `want` (a bit per signal, bit 0 = signal 1) is pending, with
 * the mask temporarily `mask`.  Returns the signal number, or 0 when the process ends.
 * `deliver` = 1: the handler runs (sigsuspend); 0: the caller gets the number (sigwait). */
static int android_wait_signal(OcerzCPU *cpu, uint64_t mask, uint64_t want, int deliver)
{
    uint64_t saved = cpu->sig_mask;
    cpu->sig_mask = mask;
    cpu->block_nokick = 1;
    int caught = 0;
    for (;;) {
        uint32_t as = ocerz_take_pending_async_sig_mask(~((uint32_t)mask << 1) & ~1u);
        if (as)
            __atomic_or_fetch(&cpu->sig_pending, (uint64_t)(as >> 1), __ATOMIC_SEQ_CST);
        uint64_t pend = __atomic_load_n(&cpu->sig_pending, __ATOMIC_SEQ_CST) & ~mask;
        uint64_t hit = want ? (pend & want) : pend;
        if (hit) {
            caught = __builtin_ctzll(hit) + 1;
            __atomic_and_fetch(&cpu->sig_pending, ~(1ull << (caught - 1)), __ATOMIC_SEQ_CST);
            break;
        }
        if (__atomic_load_n(&cpu->vm->exited, __ATOMIC_ACQUIRE) || cpu->interrupt)
            break;
        struct timespec ts = { 0, 2 * 1000 * 1000 };
        nanosleep(&ts, NULL);
    }
    cpu->block_nokick = 0;
    cpu->sig_mask = saved;
    if (caught && deliver) {
        g_deliver_src = 1;
        if (!ocerz_signal_deliver(cpu, caught, 0, 0, 0))
            __atomic_or_fetch(&cpu->sig_pending, 1ull << (caught - 1), __ATOMIC_SEQ_CST);
    }
    return caught;
}

/* kevent/kevent64 body, shared by 363 (32-byte struct kevent) and 369
 * (48-byte struct kevent64_s, ext[2] at 32..47, plus a flags word and the
 * timeout as a seventh argument).  Returns the number of events or a negative
 * errno. */
static int okq_kevent_run(struct okq *k, uint64_t chg, int nch, uint64_t evl, int nev,
                          int rec, int immediate, uint64_t timeout_ptr)
{
    int nc = 0;
    uint64_t now = okq_now_ns();
    uint8_t ev[48];
    for (int i = 0; i < nch; i++) {
        uint8_t *src = (uint8_t *)guest_ptr(chg + (uint64_t)i * (uint64_t)rec);
        memcpy(ev, src, (size_t)rec);
        int e = okq_apply(k, ev, now);
        if (e) {
            /* report as an EV_ERROR event if there is room */
            if (nc < nev) {
                uint16_t flags; memcpy(&flags, ev + 10, 2);
                flags |= OEV_ERROR;
                memcpy(ev + 10, &flags, 2);
                int64_t ed = e;
                memcpy(ev + 16, &ed, 8);
                memcpy((uint8_t *)guest_ptr(evl + (uint64_t)nc * (uint64_t)rec), ev, (size_t)rec);
                nc++;
            } else {
                return -e;
            }
        }
    }
    /* collect ready events: epoll ones and a due timer */
    if (nc < nev) {
        int want = nev - nc;
        struct epoll_event ee[64];
        int n = epoll_wait(k->epfd, ee, want > 64 ? 64 : want, 0);
        for (int i = 0; i < n && nc < nev; i++) {
            uint8_t *dst = (uint8_t *)guest_ptr(evl + (uint64_t)nc * (uint64_t)rec);
            memset(ev, 0, (size_t)rec);
            uint64_t ident = ee[i].data.u64 >> 1;
            int16_t filter = (ee[i].data.u64 & 1) ? OEVFILT_WRITE : OEVFILT_READ;
            uint16_t flags = OEV_ADD;
            int64_t data = (ee[i].events & EPOLLIN) ? 1 : 0;
            memcpy(ev + 0, &ident, 8);
            memcpy(ev + 8, &filter, 2);
            memcpy(ev + 10, &flags, 2);
            memcpy(ev + 16, &data, 8);
            memcpy(dst, ev, (size_t)rec);
            nc++;
        }
        if (k->timer_armed && nc < nev && now >= k->timer_due_ns) {
            uint8_t *dst = (uint8_t *)guest_ptr(evl + (uint64_t)nc * (uint64_t)rec);
            memset(ev, 0, (size_t)rec);
            memcpy(ev + 0, &k->timer_ident, 8);
            int16_t filter = OEVFILT_TIMER;
            memcpy(ev + 8, &filter, 2);
            memcpy(ev + 10, &k->timer_flags, 2);
            memcpy(ev + 12, &k->timer_fflags, 4);
            int64_t d = (int64_t)k->timer_period_ns;
            memcpy(ev + 16, &d, 8);
            memcpy(ev + 24, &k->timer_udata, 8);
            memcpy(dst, ev, (size_t)rec);
            nc++;
            if (k->timer_periodic)
                k->timer_due_ns = now + k->timer_period_ns;
            else
                k->timer_armed = 0;
        }
    }
    /* nothing ready: honour the timeout (a null timeout waits for an event) */
    if (nc == 0 && nev > 0) {
        int wait_ms = 0;
        if (immediate) {
            wait_ms = 0;
        } else if (timeout_ptr) {
            int64_t sec, nsec;
            memcpy(&sec, (uint8_t *)guest_ptr(timeout_ptr) + 0, 8);
            memcpy(&nsec, (uint8_t *)guest_ptr(timeout_ptr) + 8, 8);
            if (sec < 0 || nsec < 0 || nsec >= 1000000000LL)
                return -EINVAL;
            wait_ms = (int)(sec * 1000 + (nsec + 999999) / 1000000);
        } else {
            wait_ms = -1;
        }
        {
            int64_t tmo = wait_ms;
            if (k->timer_armed) {
                uint64_t now2 = okq_now_ns();
                int64_t tleft = (int64_t)((k->timer_due_ns - now2) / 1000000);
                if (tleft < 0) tleft = 0;
                if (tmo < 0 || tleft < tmo) tmo = tleft;
            }
            struct epoll_event ee[64];
            int n = tmo == 0 ? epoll_wait(k->epfd, ee, 64, 0)
                             : epoll_wait(k->epfd, ee, 64, (int)(tmo < 0 ? 1000 : tmo));
            if (n > 0) {
                for (int i = 0; i < n && nc < nev; i++) {
                    uint8_t *dst = (uint8_t *)guest_ptr(evl + (uint64_t)nc * (uint64_t)rec);
                    memset(ev, 0, (size_t)rec);
                    uint64_t ident = ee[i].data.u64 >> 1;
                    int16_t filter = (ee[i].data.u64 & 1) ? OEVFILT_WRITE : OEVFILT_READ;
                    uint16_t flags = OEV_ADD;
                    int64_t data = (ee[i].events & EPOLLIN) ? 1 : 0;
                    memcpy(ev, &ident, 8); memcpy(ev + 8, &filter, 2); memcpy(ev + 10, &flags, 2);
                    memcpy(ev + 16, &data, 8);
                    memcpy(dst, ev, (size_t)rec);
                    nc++;
                }
            }
        }
    }
    return nc;
}

int ocerz_handle_syscall(struct OcerzVM *vm, OcerzCPU *cpu)
{
    uint64_t rax = cpu->gpr[OCERZ_RAX];
    int class = (int)((rax >> 24) & 0xff);
    int num = (int)(rax & 0xffffff);
    uint64_t a[6] = { cpu->gpr[OCERZ_RDI], cpu->gpr[OCERZ_RSI], cpu->gpr[OCERZ_RDX],
                      cpu->gpr[OCERZ_R10], cpu->gpr[OCERZ_R8],  cpu->gpr[OCERZ_R9] };

    if (class == 2) {          /* BSD */
        switch (num) {
        case 1:                /* exit */
            ocerz_vm_request_exit(vm, (int)(uint32_t)a[0] & 0xff);
            return OCERZ_STEP_EXIT;
        case 3: {              /* read(fd, buf, n) */
            ssize_t r = (ssize_t)syscall(SYS_read, (int)(int64_t)a[0], guest_ptr(a[1]), (size_t)a[2]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 4: {              /* write(fd, buf, n) */
            ssize_t r = (ssize_t)syscall(SYS_write, (int)(int64_t)a[0], guest_ptr(a[1]), (size_t)a[2]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 6: {              /* close(fd) */
            struct okq *k = okq_get((int)(int64_t)a[0]);
            if (k) { memset(k, 0, sizeof *k); }
            int r = (int)syscall(SYS_close, (int)(int64_t)a[0]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 41: {             /* dup(fd) */
            int r = (int)syscall(SYS_dup, (int)(int64_t)a[0]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 90: {             /* dup2(from, to) */
            int r = (int)syscall(SYS_dup3, (int)(int64_t)a[0], (int)(int64_t)a[1], 0);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 42: {             /* pipe(fd[2]) -- Darwin writes two 32-bit fds */
            int fds[2];
            if (pipe(fds) < 0) { ret_err(cpu, errno); break; }
            if (a[0]) {
                ocerz_st(a[0], 4, (uint64_t)(uint32_t)fds[0]);
                ocerz_st(a[0] + 4, 4, (uint64_t)(uint32_t)fds[1]);
            }
            ret_ok(cpu, 0);
            break;
        }
        case 20:               /* getpid() */
            ret_ok(cpu, (uint64_t)getpid());
            break;
        case 39:               /* getppid() */
            ret_ok(cpu, (uint64_t)getppid());
            break;
        case 24:               /* getuid() */
            ret_ok(cpu, (uint64_t)getuid());
            break;
        case 25:               /* geteuid() */
            ret_ok(cpu, (uint64_t)geteuid());
            break;
        case 47:               /* getgid() */
            ret_ok(cpu, (uint64_t)getgid());
            break;
        case 43:               /* getegid() */
            ret_ok(cpu, (uint64_t)getegid());
            break;
        case 89:               /* getdtablesize() */
            ret_ok(cpu, 1024);
            break;
        case 116: {            /* gettimeofday(timeval*, timezone*) -- Darwin timeval */
            struct timeval tv;
            if (gettimeofday(&tv, NULL) < 0) { ret_err(cpu, errno); break; }
            if (a[0]) {
                ocerz_st(a[0], 8, (uint64_t)tv.tv_sec);
                ocerz_st(a[0] + 8, 8, (uint64_t)tv.tv_usec);
            }
            if (a[1]) {
                /* Darwin's struct timezone: two ints, minutes west of Greenwich */
                ocerz_st(a[1], 4, 0);
                ocerz_st(a[1] + 4, 4, 0);
            }
            ret_ok(cpu, 0);
            break;
        }
        case 92: {             /* fcntl(fd, cmd, arg) -- Darwin's cmd numbers and struct flock differ */
            int fd = (int)(int64_t)a[0];
            int cmd = (int)a[1];
            long r;
            /* Darwin: F_DUPFD 0, F_GETFD 1, F_SETFD 2, F_GETFL 3, F_SETFL 4,
               F_GETOWN 5, F_SETOWN 6, F_GETLK 7, F_SETLK 8, F_SETLKW 9,
               F_DUPFD_CLOEXEC 67.  Linux: the first five agree, F_GETOWN 9 /
               F_SETOWN 8 are swapped, F_GETLK 5 / F_SETLK 6 / F_SETLKW 7, and
               F_DUPFD_CLOEXEC is 1030. */
            if (cmd == 0)
                r = syscall(SYS_fcntl, fd, F_DUPFD, (int)a[2]);
            else if (cmd == 1)
                r = syscall(SYS_fcntl, fd, F_GETFD, 0);
            else if (cmd == 2)
                r = syscall(SYS_fcntl, fd, F_SETFD, (int)a[2]);
            else if (cmd == 3) {   /* F_GETFL: answer in Darwin's flag values */
                r = syscall(SYS_fcntl, fd, F_GETFL, 0);
                if (r >= 0)
                    r = (long)linux_to_darwin_open_flags((int)r);
            } else if (cmd == 4) { /* F_SETFL: the guest's flags are Darwin's */
                int df = (int)a[2];
                int lf = 0;
                if (df & DARWIN_O_NONBLOCK) lf |= O_NONBLOCK;
                if (df & DARWIN_O_APPEND) lf |= O_APPEND;
                r = syscall(SYS_fcntl, fd, F_SETFL, lf);
            }
            else if (cmd == 5)
                r = syscall(SYS_fcntl, fd, F_GETOWN, 0);
            else if (cmd == 6)
                r = syscall(SYS_fcntl, fd, F_SETOWN, (int)a[2]);
            else if (cmd == 7 || cmd == 8 || cmd == 9) {
                /* struct flock, Darwin x86_64 (24 bytes): l_start(8) 0, l_len(8) 8,
                   l_pid(4) 16, l_type(2) 20, l_whence(2) 22.  Linux aarch64 (32
                   bytes): l_type(2) 0, l_whence(2) 2, l_start(8) 8, l_len(8) 16,
                   l_pid(4) 24.  The lock type also differs: Darwin F_RDLCK 1,
                   F_WRLCK 3, F_UNLCK 2; Linux F_RDLCK 0, F_WRLCK 1, F_UNLCK 2. */
                struct flock fl;
                memset(&fl, 0, sizeof fl);
                uint64_t g = a[2];
                int16_t dt = (int16_t)ocerz_ld(g + 20, 2);
                int16_t dw = (int16_t)ocerz_ld(g + 22, 2);
                fl.l_type = dt == 1 ? F_RDLCK : dt == 3 ? F_WRLCK : F_UNLCK;
                fl.l_whence = dw;
                fl.l_start = (off_t)ocerz_ld(g, 8);
                fl.l_len = (off_t)ocerz_ld(g + 8, 8);
                fl.l_pid = (pid_t)ocerz_ld(g + 16, 4);
                int lcmd = cmd == 7 ? F_GETLK : cmd == 8 ? F_SETLK : F_SETLKW;
                r = syscall(SYS_fcntl, fd, lcmd, &fl);
                if (r >= 0 && cmd == 7) {
                    ocerz_st(g, 8, (uint64_t)fl.l_start);
                    ocerz_st(g + 8, 8, (uint64_t)fl.l_len);
                    ocerz_st(g + 16, 4, (uint64_t)(uint32_t)fl.l_pid);
                    int16_t t = fl.l_type == F_RDLCK ? 1 : fl.l_type == F_WRLCK ? 3 : 2;
                    ocerz_st(g + 20, 2, (uint64_t)(uint16_t)t);
                    ocerz_st(g + 22, 2, (uint64_t)(uint16_t)fl.l_whence);
                }
            } else if (cmd == 67)
                r = syscall(SYS_fcntl, fd, F_DUPFD_CLOEXEC, (int)a[2]);
            else if (cmd == 48 || cmd == 45)
                r = 0;   /* F_NOCACHE / F_RDAHEAD: Darwin-only hints, accepted as a no-op */
            else
                r = syscall(SYS_fcntl, fd, cmd, a[2]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 202: {            /* sysctl(name, namelen, oldp, oldlenp, newp, newlen) */
            /* What a program asks Darwin's kernel about the machine: the common
             * CTL_KERN / CTL_HW MIBs, answered like the host libc bridge in
             * Machlator (darwin_sysctl_env.cpp): strings NUL-terminated with
             * oldlenp = strlen+1, numbers in their natural width, oldp NULL
             * queries the needed size, a short buffer copies what fits and
             * fails with ENOMEM (Darwin's sysctl_io_string / sysctl_io_number). */
            if (!a[0] || a[1] < 2 || !a[3]) { ret_err(cpu, EINVAL); break; }
            int mib[6];
            for (unsigned i = 0; i < a[1] && i < 6; i++)
                mib[i] = (int)ocerz_ld(a[0] + (uint64_t)i * 4, 4);
            unsigned namelen = (unsigned)a[1];
            uint64_t oldp = a[2];
            size_t oldlen = (size_t)ocerz_ld(a[3], 8);
            const char *s = NULL;
            uint64_t num = 0;
            int nw = 0;        /* number width in bytes: 0 means none */
            if (mib[0] == 1 /* CTL_KERN */ && namelen == 2) {
                if (mib[1] == 2) { s = "24.5.0"; }            /* KERN_OSRELEASE */
                else if (mib[1] == 10) { s = "machlator"; }    /* KERN_HOSTNAME */
                else if (mib[1] == 1) { s = "Darwin"; }        /* KERN_OSTYPE */
            } else if (mib[0] == 6 /* CTL_HW */ && namelen == 2) {
                if (mib[1] == 1) { s = "arm64"; }              /* HW_MACHINE */
                else if (mib[1] == 2) { s = "Mac14,2"; }       /* HW_MODEL */
                else if (mib[1] == 3 || mib[1] == 25) { num = (uint64_t)sysconf(_SC_NPROCESSORS_ONLN); nw = 4; }
                else if (mib[1] == 7) { num = (uint64_t)getpagesize(); nw = 4; }   /* HW_PAGESIZE */
                else if (mib[1] == 24) {                       /* HW_MEMSIZE */
                    struct sysinfo si;
                    num = sysinfo(&si) == 0 ? (uint64_t)si.totalram * si.mem_unit : 8ULL << 30;
                    nw = 8;
                }
            }
            if (!s && !nw) { ret_err(cpu, ENOENT); break; }
            if (s) {
                size_t need = strlen(s) + 1;
                if (!oldp) { ocerz_st(a[3], 8, need); ret_ok(cpu, 0); break; }
                size_t cp = oldlen < need ? oldlen : need;
                memcpy(guest_ptr(oldp), s, cp);
                ocerz_st(a[3], 8, need);
                if (need > cp) { ret_err(cpu, ENOMEM); break; }
                ret_ok(cpu, 0);
            } else {
                if (!oldp) { ocerz_st(a[3], 8, (uint64_t)nw); ret_ok(cpu, 0); break; }
                if (oldlen < (size_t)nw) { ocerz_st(a[3], 8, (uint64_t)nw); ret_err(cpu, ENOMEM); break; }
                memcpy(guest_ptr(oldp), &num, (size_t)nw);
                ocerz_st(a[3], 8, (uint64_t)nw);
                ret_ok(cpu, 0);
            }
            break;
        }
        case 194: {            /* getrlimit(which, rl) -- Darwin resource numbers differ from Linux */
            struct rlimit rl;
            int which = (int)(int64_t)a[0];
            int lw = which == 4 ? RLIMIT_CORE : which == 5 ? RLIMIT_CPU :
                     which == 1 ? RLIMIT_FSIZE : which == 2 ? RLIMIT_DATA : which == 3 ? RLIMIT_STACK :
                     which == 6 ? RLIMIT_RSS : which == 7 ? RLIMIT_NPROC : which == 8 ? RLIMIT_NOFILE :
                     which == 9 ? RLIMIT_MEMLOCK : which == 0 ? RLIMIT_CPU : -1;
            if (lw < 0 || getrlimit(lw, &rl) < 0) { ret_err(cpu, errno); break; }
            ocerz_st(a[1], 8, (uint64_t)rl.rlim_cur);
            ocerz_st(a[1] + 8, 8, (uint64_t)rl.rlim_max);
            ret_ok(cpu, 0);
            break;
        }
        case 195: {            /* setrlimit(which, rl) */
            struct rlimit rl;
            int which = (int)(int64_t)a[0];
            int lw = which == 4 ? RLIMIT_CORE : which == 5 ? RLIMIT_CPU :
                     which == 1 ? RLIMIT_FSIZE : which == 2 ? RLIMIT_DATA : which == 3 ? RLIMIT_STACK :
                     which == 6 ? RLIMIT_RSS : which == 7 ? RLIMIT_NPROC : which == 8 ? RLIMIT_NOFILE :
                     which == 9 ? RLIMIT_MEMLOCK : which == 0 ? RLIMIT_CPU : -1;
            if (lw < 0) { ret_err(cpu, EINVAL); break; }
            rl.rlim_cur = (rlim_t)ocerz_ld(a[1], 8);
            rl.rlim_max = (rlim_t)ocerz_ld(a[1] + 8, 8);
            if (setrlimit(lw, &rl) < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 201: {            /* ftruncate(fd, len) */
            int r = (int)syscall(SYS_ftruncate, (int)(int64_t)a[0], (off_t)a[1]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 128: {            /* rename(old, new) */
            const char *o = (const char *)guest_ptr(a[0]);
            const char *n = (const char *)guest_ptr(a[1]);
            if (rename(o, n) < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 15: {             /* chmod(path, mode) */
            int r = (int)syscall(SYS_fchmodat, AT_FDCWD, (const char *)guest_ptr(a[0]), (mode_t)a[1], 0);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 60: {             /* umask(mask) */
            mode_t m = umask((mode_t)a[0]);
            ret_ok(cpu, (uint64_t)m);
            break;
        }
        case 95: {             /* fsync(fd) */
            int r = (int)syscall(SYS_fsync, (int)(int64_t)a[0]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 153: {            /* pread(fd, buf, n, off) */
            ssize_t r = (ssize_t)syscall(SYS_pread64, (int)(int64_t)a[0], guest_ptr(a[1]), (size_t)a[2], (off_t)a[3]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 154: {            /* pwrite(fd, buf, n, off) */
            ssize_t r = (ssize_t)syscall(SYS_pwrite64, (int)(int64_t)a[0], guest_ptr(a[1]), (size_t)a[2], (off_t)a[3]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 58: {             /* readlink(path, buf, len) */
            ssize_t r = readlink((const char *)guest_ptr(a[0]), (char *)guest_ptr(a[1]), (size_t)a[2]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 57: {             /* symlink(target, path) */
            if (symlink((const char *)guest_ptr(a[0]), (const char *)guest_ptr(a[1])) < 0) {
                ret_err(cpu, errno); break;
            }
            ret_ok(cpu, 0);
            break;
        }
        case 16: {             /* chown(path, uid, gid) */
            int r = (int)syscall(SYS_fchownat, AT_FDCWD, (const char *)guest_ptr(a[0]),
                                 (uid_t)a[1], (gid_t)a[2], 0);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 123: {            /* fchown(fd, uid, gid) */
            int r = (int)syscall(SYS_fchown, (int)(int64_t)a[0], (uid_t)a[1], (gid_t)a[2]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 124: {            /* fchmod(fd, mode) */
            int r = (int)syscall(SYS_fchmod, (int)(int64_t)a[0], (mode_t)a[1]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 500: {            /* getentropy(buf, len) -- read from /dev/urandom (bionic has no getentropy
                                   before API 28, and the NDK target here is 24) */
            if (a[1] > 256) { ret_err(cpu, EIO); break; }
            int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
            if (fd < 0) { ret_err(cpu, errno); break; }
            uint64_t done = 0;
            int e = 0;
            while (done < a[1]) {
                ssize_t n = read(fd, (char *)guest_ptr(a[0] + done), (size_t)(a[1] - done));
                if (n <= 0) { e = n < 0 ? errno : EIO; break; }
                done += (uint64_t)n;
            }
            close(fd);
            if (e) { ret_err(cpu, e); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 157:              /* statfs(path, buf) */
        case 345:              /* statfs64(path, buf) -- the 10.4-era name of the same call */
        case 158:              /* fstatfs(fd, buf) */
        case 346: {            /* fstatfs64(fd, buf) -- Darwin 64-bit struct statfs: 2160 bytes */
            struct statfs st;
            int r = (num == 157 || num == 345) ? statfs((const char *)guest_ptr(a[0]), &st)
                                               : fstatfs((int)(int64_t)a[0], &st);
            if (r < 0) { ret_err(cpu, errno); break; }
            uint8_t b[2160];
            memset(b, 0, sizeof b);
            memcpy(b + 0, &st.f_bsize, 4);
            memcpy(b + 4, &st.f_bsize, 4);   /* Darwin f_iosize: the optimal transfer size, f_bsize here */
            memcpy(b + 8, &st.f_blocks, 8);
            memcpy(b + 16, &st.f_bfree, 8);
            memcpy(b + 24, &st.f_bavail, 8);
            memcpy(b + 32, &st.f_files, 8);
            memcpy(b + 40, &st.f_ffree, 8);
            memcpy(b + 72, &st.f_type, 4);      /* f_fsid(8)+f_owner(8)+f_type */
            memcpy(b + 76, &st.f_flags, 4);
            /* f_fstypename at 80, f_mntonname at 112(1024), f_mntfromname at 1136(1024) */
            b[80] = 0;
            for (int i = 0; i < 2160; i++)
                ocerz_st(a[1] + (uint64_t)i, 1, b[i]);
            ret_ok(cpu, 0);
            break;
        }
        case 93: {             /* select(nfds, readfds, writefds, exceptfds, timeout) -- Darwin fd_set is 32-bit words */
            int nfds = (int)a[0];
            if (nfds < 0 || nfds > 1024) { ret_err(cpu, EINVAL); break; }
            /* Darwin's fd_set is 32-bit words (128 bytes = 1024 bits) and
               Linux's is 64-bit words (same 128 bytes): bit i is byte i/8,
               bit i%8 in both, so the words copy straight across. */
            unsigned char rb[128], wb[128], eb[128];
            memset(rb, 0, sizeof rb); memset(wb, 0, sizeof wb); memset(eb, 0, sizeof eb);
            for (int i = 0; i < 128; i++) {
                if (a[1]) rb[i] = (unsigned char)ocerz_ld(a[1] + (uint64_t)i, 1);
                if (a[2]) wb[i] = (unsigned char)ocerz_ld(a[2] + (uint64_t)i, 1);
                if (a[3]) eb[i] = (unsigned char)ocerz_ld(a[3] + (uint64_t)i, 1);
            }
            fd_set rs, ws, es;
            memcpy(&rs, rb, sizeof rs);
            memcpy(&ws, wb, sizeof ws);
            memcpy(&es, eb, sizeof es);
            struct timeval tv, *tvp = NULL;
            if (a[4]) {
                tv.tv_sec = (time_t)ocerz_ld(a[4], 8);
                tv.tv_usec = (suseconds_t)ocerz_ld(a[4] + 8, 8);
                tvp = &tv;
            }
            int r = select(nfds, a[1] ? &rs : NULL, a[2] ? &ws : NULL, a[3] ? &es : NULL, tvp);
            if (r < 0) { ret_err(cpu, errno); break; }
            if (a[1]) { memcpy(rb, &rs, sizeof rb); for (int i = 0; i < 128; i++) ocerz_st(a[1] + (uint64_t)i, 1, rb[i]); }
            if (a[2]) { memcpy(wb, &ws, sizeof wb); for (int i = 0; i < 128; i++) ocerz_st(a[2] + (uint64_t)i, 1, wb[i]); }
            if (a[3]) { memcpy(eb, &es, sizeof eb); for (int i = 0; i < 128; i++) ocerz_st(a[3] + (uint64_t)i, 1, eb[i]); }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 230: {            /* poll(fds, nfds, timeout) -- Darwin pollfd {int fd; short events; short revents} */
            if (a[1] > 1024) { ret_err(cpu, EINVAL); break; }
            struct pollfd pfds[1024];
            uint32_t n = (uint32_t)a[1];
            for (uint32_t i = 0; i < n; i++) {
                pfds[i].fd = (int)ocerz_ld(a[0] + (uint64_t)i * 8, 4);
                pfds[i].events = (short)ocerz_ld(a[0] + (uint64_t)i * 8 + 4, 2);
                pfds[i].revents = 0;
            }
            int r = poll(n ? pfds : NULL, n, (int)a[2]);
            if (r < 0) { ret_err(cpu, errno); break; }
            for (uint32_t i = 0; i < n; i++)
                ocerz_st(a[0] + (uint64_t)i * 8 + 6, 2, (uint64_t)(uint16_t)pfds[i].revents);
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 327: {            /* issetugid() */
            ret_ok(cpu, 0);
            break;
        }
        case 326: {            /* __getcwd(buf, size) -- Darwin's getcwd syscall */
            char cwd[1024];
            if (!getcwd(cwd, sizeof cwd)) { ret_err(cpu, errno); break; }
            size_t len = strlen(cwd) + 1;
            if (len > a[1]) { ret_err(cpu, ERANGE); break; }
            memcpy(guest_ptr(a[0]), cwd, len);
            ret_ok(cpu, 0);
            break;
        }
        case 54: {             /* ioctl(fd, req, arg) -- Darwin's request numbers differ */
            unsigned long req = (unsigned long)a[1];
            unsigned long host = req;
            /* Darwin x86_64: FIONBIO 0x8004667e, FIONREAD 0x4004667f,
               TIOCGWINSZ 0x40087468, FIOCLEX 0x20006601, FIONCLEX 0x20006602;
               Linux has different encodings for the same five. */
            switch ((uint32_t)req) {
            case 0x8004667eu: host = FIONBIO; break;
            case 0x4004667fu: host = FIONREAD; break;
            case 0x40087468u: host = TIOCGWINSZ; break;
            case 0x20006601u: host = FIOCLEX; break;
            case 0x20006602u: host = FIONCLEX; break;
            default: break;
            }
            /* a mapped request's third argument is a pointer inside the guest's
               arena: the host ioctl needs the host address */
            uint64_t arg = a[2];
            if (host != req && arg && ocerz_addr_readable(arg))
                arg = (uint64_t)(uintptr_t)guest_ptr(arg);
            long r = syscall(SYS_ioctl, (int)(int64_t)a[0], host, arg);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 199: {            /* lseek(fd, off, whence) */
            off_t r = (off_t)syscall(SYS_lseek, (int)(int64_t)a[0], (off_t)a[1], (int)a[2]);
            if (r < 0 && r != (off_t)-1) { ret_err(cpu, errno); break; }
            if (r == (off_t)-1) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 197: {            /* mmap(addr, len, prot, flags, fd, off) */
            uint64_t g = 0;
            int e = guest_mmap(vm, cpu, a, &g);
            if (e) { ret_err(cpu, e); break; }
            ret_ok(cpu, g);
            break;
        }
        case 73: {             /* munmap(addr, len) */
            shared_map_remove(a[0], a[1]);
            ocerz_unmap(a[0], a[1]);
            ret_ok(cpu, 0);
            break;
        }
        case 65: {             /* msync(addr, len, flags) */
            shared_map_flush(a[0], a[1]);
            ret_ok(cpu, 0);
            break;
        }
        case 74: {             /* mprotect(addr, len, prot) */
            int rc = ocerz_protect(a[0], a[1], (int)a[2]);
            if (rc != OCERZ_OK) { ret_err(cpu, EINVAL); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 75:               /* madvise(addr, len, advice) */
            ret_ok(cpu, 0);
            break;
        case 5: {              /* open(path, flags, mode) */
            const char *path = (const char *)guest_ptr(a[0]);
            int flags = darwin_to_linux_open_flags((int)a[1]);
            int r = (int)syscall(SYS_openat, AT_FDCWD, path, flags, (mode_t)a[2]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 188:              /* stat(path, buf) */
        case 338:              /* stat64(path, buf) -- the 10.4-era name */
        case 190:              /* lstat(path, buf) */
        case 340: {            /* lstat64(path, buf) -- aarch64 Linux has only newfstatat */
            const char *path = (const char *)guest_ptr(a[0]);
            struct stat st;
            long r = syscall(SYS_newfstatat, AT_FDCWD, path, &st,
                             (num == 190 || num == 340) ? AT_SYMLINK_NOFOLLOW : 0);
            if (r < 0) { ret_err(cpu, errno); break; }
            write_darwin_stat(a[1], &st);
            ret_ok(cpu, 0);
            break;
        }
        case 189:              /* fstat(fd, buf) */
        case 339: {            /* fstat64(fd, buf) */
            struct stat st;
            int r = (int)syscall(SYS_fstat, (int)(int64_t)a[0], &st);
            if (r < 0) { ret_err(cpu, errno); break; }
            write_darwin_stat(a[1], &st);
            ret_ok(cpu, 0);
            break;
        }
        case 33: {             /* access(path, mode) */
            const char *path = (const char *)guest_ptr(a[0]);
            int r = (int)syscall(SYS_faccessat, AT_FDCWD, path, (int)a[1], 0);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 46: {             /* sigaction(sig, act, oact) -- real: the handler gets a Darwin frame */
            int e = android_sigaction_syscall(cpu, a);
            if (e) { ret_err(cpu, e); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 48: {             /* sigprocmask(how, set, oset) */
            android_sigprocmask_syscall(cpu, a);
            ret_ok(cpu, 0);
            break;
        }
        case 53: {             /* sigaltstack(ss, oss) */
            android_sigaltstack_syscall(cpu, a);
            ret_ok(cpu, 0);
            break;
        }
        case 37: {             /* kill(pid, sig) -- delivers to this guest's handler when it has one */
            /* ret_ok first: the handler's frame saves rax, which must be kill's return value
               (0), not the syscall number.  android_kill_syscall then builds the frame and
               moves rip to the trampoline. */
            ret_ok(cpu, 0);
            int e = android_kill_syscall(vm, cpu, a);
            if (e) ret_err(cpu, e);
            break;
        }
        case 184: {            /* sigreturn(ucontext, flavor) -- the trampoline's way back */
            int e = android_sigreturn_syscall(cpu, a);
            if (e) { ret_err(cpu, e); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 52: {             /* sigpending(set) */
            if (a[0])
                ocerz_st(a[0], 4, (uint32_t)cpu->sig_pending);
            ret_ok(cpu, 0);
            break;
        }
        case 111: {            /* sigsuspend(set) */
            uint32_t mask = (uint32_t)a[0];
            (void)android_wait_signal(cpu, mask, 0, 1);
            ret_err(cpu, EINTR);   /* sigsuspend always returns EINTR */
            break;
        }
        case 330: {            /* __sigwait(set, sigp) */
            uint32_t want = a[0] ? (uint32_t)ocerz_ld(a[0], 4) : 0;
            /* the wanted signals are normally *blocked* (that is how sigwait is used), so the
               wait must look at them without the mask hiding them: pass a mask that lets them
               through.  No handler runs (deliver = 0): the number goes to the caller. */
            int got = android_wait_signal(cpu, cpu->sig_mask & ~(uint64_t)want, (uint64_t)want, 0);
            if (!got) { ret_err(cpu, EINTR); break; }
            if (a[1]) ocerz_st(a[1], 4, (uint64_t)got);
            ret_ok(cpu, 0);
            break;
        }
        case 328: {            /* __pthread_kill(thread, sig) */
            uint64_t pth = a[0];
            int sig = (int)a[1];
            if (sig < 0 || sig > 31) { ret_err(cpu, EINVAL); break; }
            if (sig == 0) { ret_ok(cpu, 0); break; }
            /* our own thread block: bsdthread_create wrote it into the TSD self slot that
               gs_base points at; the main thread has no block (gs_base == 0), so a call with
               thread == 0 means "this thread" as well */
            uint64_t my_pth = cpu->gs_base ? ocerz_ld(cpu->gs_base, 8) : 0;
            OcerzCPU *target = (pth == 0 || pth == my_pth) ? cpu : android_thr_find(pth);
            if (!target) { ret_err(cpu, ESRCH); break; }
            uint64_t bit = 1ull << (sig - 1);
            if (target == cpu) {
                /* self: deliver now if unmasked (kill's semantics), else leave pending */
                if (cpu->sig_mask & bit) {
                    __atomic_or_fetch(&cpu->sig_pending, bit, __ATOMIC_SEQ_CST);
                } else {
                    g_deliver_src = 1;
                    if (!ocerz_signal_deliver(cpu, sig, 0, 0, 0))
                        __atomic_or_fetch(&cpu->sig_pending, bit, __ATOMIC_SEQ_CST);
                }
            } else {
                /* another guest thread: its pending bit; it is delivered at that
                   thread's next signal check point (vm.c's loop tests sig_pending) */
                __atomic_or_fetch(&target->sig_pending, bit, __ATOMIC_SEQ_CST);
            }
            ret_ok(cpu, 0);
            break;
        }
        case 344:              /* getdirentries64(fd, buf, nbytes, basep) */
        case 196: {            /* getdirentries(fd, buf, nbytes, basep) -- 32-bit inode flavour */
            int d_fd = (int)(int64_t)a[0];
            uint64_t d_buf = a[1];
            int d_nbytes = (int)(int64_t)a[2];
            if (d_nbytes <= 0)
                return ret_err(cpu, EINVAL), OCERZ_STEP_OK;
            uint8_t *tmp = (uint8_t *)malloc(8192);
            if (!tmp)
                return ret_err(cpu, ENOMEM), OCERZ_STEP_OK;
            long n = syscall(SYS_getdents64, d_fd, tmp, 8192);
            if (n < 0) {
                int e = errno;
                free(tmp);
                ret_err(cpu, e);
                break;
            }
            /* Convert Linux dirent64 into Darwin's struct dirent: ino(8), seekoff(8),
               reclen(2), namlen(2), type(1), name[1024].  Each Darwin entry fills a
               whole fixed 1044 bytes (as Machlator's darwin_readdir does: d_reclen is
               sizeof(DarwinDirent)); an entry that does not fit stops the batch. */
            int written = 0;
            for (long pos = 0; pos + 19 <= n; ) {
                uint64_t ino;
                int64_t off2;
                uint16_t l_reclen;
                uint8_t l_type;
                memcpy(&ino, tmp + pos, 8);
                memcpy(&off2, tmp + pos + 8, 8);
                memcpy(&l_reclen, tmp + pos + 16, 2);
                memcpy(&l_type, tmp + pos + 18, 1);
                const char *nm = (const char *)(tmp + pos + 19);
                size_t nlen = strnlen(nm, (size_t)(l_reclen > 19 ? l_reclen - 19 : 0));
                if (written + 1044 > d_nbytes)
                    break;
                uint8_t e[1044];
                memset(e, 0, sizeof e);
                memcpy(e + 0, &ino, 8);
                memcpy(e + 8, &off2, 8);
                uint16_t reclen = 1044, namlen = (uint16_t)nlen;
                memcpy(e + 16, &reclen, 2);
                memcpy(e + 18, &namlen, 2);
                e[20] = l_type;
                memcpy(e + 21, nm, nlen > 1023 ? 1023 : nlen);
                for (int k = 0; k < 1044; k++)
                    ocerz_st(d_buf + (uint64_t)(written + k), 1, e[k]);
                written += 1044;
                pos += l_reclen;
            }
            if (a[3]) {
                off_t o = lseek(d_fd, 0, SEEK_CUR);
                if (o >= 0)
                    ocerz_st(a[3], 8, (uint64_t)o);
            }
            free(tmp);
            ret_ok(cpu, (uint64_t)written);
            break;
        }
        case 136: {            /* mkdir(path, mode) */
            const char *path = (const char *)guest_ptr(a[0]);
            int r = (int)syscall(SYS_mkdirat, AT_FDCWD, path, (mode_t)a[1]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 137: {            /* rmdir(path) */
            const char *path = (const char *)guest_ptr(a[0]);
            long r = syscall(SYS_unlinkat, AT_FDCWD, path, AT_REMOVEDIR);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 10: {             /* unlink(path) */
            const char *path = (const char *)guest_ptr(a[0]);
            long r = syscall(SYS_unlinkat, AT_FDCWD, path, 0);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 12: {             /* chdir(path) */
            const char *path = (const char *)guest_ptr(a[0]);
            int r = (int)syscall(SYS_chdir, path);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 97: {             /* socket(domain, type, protocol) */
            int r = (int)syscall(SYS_socket, af_to_host((int)a[0]), (int)a[1], (int)a[2]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 98: {             /* connect(fd, addr, len) */
            struct sockaddr_storage ss;
            socklen_t sl = 0;
            int e = sockaddr_to_host(a[1], (int)a[2], &ss, &sl);
            if (e) { ret_err(cpu, e); break; }
            int r = (int)syscall(SYS_connect, (int)(int64_t)a[0], &ss, sl);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 104: {            /* bind(fd, addr, len) */
            struct sockaddr_storage ss;
            socklen_t sl = 0;
            int e = sockaddr_to_host(a[1], (int)a[2], &ss, &sl);
            if (e) { ret_err(cpu, e); break; }
            int r = (int)syscall(SYS_bind, (int)(int64_t)a[0], &ss, sl);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 106: {            /* listen(fd, backlog) */
            int r = (int)syscall(SYS_listen, (int)(int64_t)a[0], (int)a[1]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 30: {             /* accept(fd, addr, lenp) */
            struct sockaddr_storage ss;
            socklen_t sl = (socklen_t)sizeof ss;
            int r = (int)syscall(SYS_accept4, (int)(int64_t)a[0], &ss, &sl, SOCK_CLOEXEC);
            if (r < 0) { ret_err(cpu, errno); break; }
            if (a[1] && a[2]) {
                int gl = (int)ocerz_ld(a[2], 4);
                sockaddr_to_guest(a[1], gl, (const struct sockaddr *)&ss, sl);
                ocerz_st(a[2], 4, (uint64_t)sl);
            }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 31:               /* getpeername(fd, addr, lenp) */
        case 32: {             /* getsockname(fd, addr, lenp) */
            struct sockaddr_storage ss;
            socklen_t sl = (socklen_t)sizeof ss;
            int r = (int)syscall(num == 31 ? SYS_getpeername : SYS_getsockname,
                                 (int)(int64_t)a[0], &ss, &sl);
            if (r < 0) { ret_err(cpu, errno); break; }
            if (a[1] && a[2]) {
                int gl = (int)ocerz_ld(a[2], 4);
                sockaddr_to_guest(a[1], gl, (const struct sockaddr *)&ss, sl);
                ocerz_st(a[2], 4, (uint64_t)sl);
            }
            ret_ok(cpu, 0);
            break;
        }
        case 133: {            /* sendto(fd, buf, len, flags, addr, addrlen) */
            struct sockaddr_storage ss;
            socklen_t sl = 0;
            struct sockaddr *sa = NULL;
            if (a[4] && a[5]) {
                int e = sockaddr_to_host(a[4], (int)a[5], &ss, &sl);
                if (e) { ret_err(cpu, e); break; }
                sa = (struct sockaddr *)&ss;
            }
            long r = syscall(SYS_sendto, (int)(int64_t)a[0], guest_ptr(a[1]), (size_t)a[2],
                             (int)a[3], sa, sl);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 29: {             /* recvfrom(fd, buf, len, flags, addr, addrlen) */
            struct sockaddr_storage ss;
            socklen_t sl = (socklen_t)sizeof ss;
            struct sockaddr *sa = (a[4] && a[5]) ? (struct sockaddr *)&ss : NULL;
            long r = syscall(SYS_recvfrom, (int)(int64_t)a[0], guest_ptr(a[1]), (size_t)a[2],
                             (int)a[3], sa, sa ? &sl : NULL);
            if (r < 0) { ret_err(cpu, errno); break; }
            if (sa && a[4] && a[5]) {
                int gl = (int)ocerz_ld(a[5], 4);
                sockaddr_to_guest(a[4], gl, sa, sl);
                ocerz_st(a[5], 4, (uint64_t)sl);
            }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 117: {            /* getrusage(who, rusage) -- Darwin 64-bit struct rusage: two timevals (16 each), then 14 longs */
            struct rusage ru;
            int who = (int)(int64_t)a[0];
            if (getrusage(who, &ru) < 0) { ret_err(cpu, errno); break; }
            ocerz_st(a[1], 8, (uint64_t)ru.ru_utime.tv_sec);
            ocerz_st(a[1] + 8, 8, (uint64_t)ru.ru_utime.tv_usec);
            ocerz_st(a[1] + 16, 8, (uint64_t)ru.ru_stime.tv_sec);
            ocerz_st(a[1] + 24, 8, (uint64_t)ru.ru_stime.tv_usec);
            {
                const long *rest = &ru.ru_maxrss;
                for (int i = 0; i < 14 && i < (int)(sizeof ru / sizeof(long)) - 6; i++)
                    ocerz_st(a[1] + 32 + (uint64_t)i * 8, 8, (uint64_t)(int64_t)rest[i]);
            }
            ret_ok(cpu, 0);
            break;
        }
        case 138: {            /* utimes(path, times) -- two timevals (sec, usec) */
            const char *path = (const char *)guest_ptr(a[0]);
            struct timespec ts[2];
            if (a[1]) {
                ts[0].tv_sec = (time_t)ocerz_ld(a[1], 8);
                ts[0].tv_nsec = (long)(ocerz_ld(a[1] + 8, 8) * 1000);
                ts[1].tv_sec = (time_t)ocerz_ld(a[1] + 16, 8);
                ts[1].tv_nsec = (long)(ocerz_ld(a[1] + 24, 8) * 1000);
            }
            if (utimensat(AT_FDCWD, path, a[1] ? ts : NULL, 0) < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 139: {            /* futimes(fd, times) */
            struct timespec ts[2];
            if (a[1]) {
                ts[0].tv_sec = (time_t)ocerz_ld(a[1], 8);
                ts[0].tv_nsec = (long)(ocerz_ld(a[1] + 8, 8) * 1000);
                ts[1].tv_sec = (time_t)ocerz_ld(a[1] + 16, 8);
                ts[1].tv_nsec = (long)(ocerz_ld(a[1] + 24, 8) * 1000);
            }
            if (futimens((int)(int64_t)a[0], a[1] ? ts : NULL) < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 135: {            /* socketpair(domain, type, protocol, fds[2]) */
            int sv[2];
            int r = (int)syscall(SYS_socketpair, af_to_host((int)a[0]), (int)a[1], (int)a[2], sv);
            if (r < 0) { ret_err(cpu, errno); break; }
            ocerz_st(a[3], 4, (uint64_t)(uint32_t)sv[0]);
            ocerz_st(a[3] + 4, 4, (uint64_t)(uint32_t)sv[1]);
            ret_ok(cpu, 0);
            break;
        }
        case 105: {            /* setsockopt(fd, level, opt, val, len) */
            int llevel, lopt;
            int known = darwin_sockopt_to_linux((int)a[1], (int)a[2], &llevel, &lopt);
            if (!known) {
                /* a Darwin-only option (SO_NOSIGPIPE, SO_NREAD, ...): ignored, as
                   Machlator's shim does; a program that sets it expects success */
                ret_ok(cpu, 0);
                break;
            }
            /* SO_SNDTIMEO/SO_RCVTIMEO: Darwin's struct timeval is {int64 tv_sec;
               int32 tv_usec; 4 pad}; Linux reads a 64-bit tv_usec, so the padding
               (whatever the stack held) would become its high half */
            if (llevel == SOL_SOCKET && (lopt == SO_SNDTIMEO || lopt == SO_RCVTIMEO) &&
                a[3] && a[4] >= 12) {
                struct timeval tv;
                memset(&tv, 0, sizeof tv);
                tv.tv_sec = (time_t)ocerz_ld(a[3], 8);
                tv.tv_usec = (suseconds_t)ocerz_ld(a[3] + 8, 4);
                int r = (int)syscall(SYS_setsockopt, (int)(int64_t)a[0], llevel, lopt, &tv,
                                     (socklen_t)sizeof tv);
                if (r < 0) { ret_err(cpu, errno); break; }
                ret_ok(cpu, 0);
                break;
            }
            int r = (int)syscall(SYS_setsockopt, (int)(int64_t)a[0], llevel, lopt, guest_ptr(a[3]), (socklen_t)a[4]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 118: {            /* getsockopt(fd, level, opt, val, lenp) */
            int llevel, lopt;
            int known = darwin_sockopt_to_linux((int)a[1], (int)a[2], &llevel, &lopt);
            if (!known) {
                /* SO_NREAD (0x1020): the bytes readable, as FIONREAD gives them */
                if ((int)a[1] == 0xffff && (int)a[2] == 0x1020 && a[3] && a[4] && ocerz_ld(a[4], 4) >= 4) {
                    int n = 0;
                    if (ioctl((int)(int64_t)a[0], FIONREAD, &n) < 0) { ret_err(cpu, errno); break; }
                    ocerz_st(a[3], 4, (uint64_t)(uint32_t)n);
                    ocerz_st(a[4], 4, 4);
                    ret_ok(cpu, 0);
                    break;
                }
                ret_err(cpu, ENOPROTOOPT);
                break;
            }
            socklen_t sl = (socklen_t)ocerz_ld(a[4], 4);
            int r = (int)syscall(SYS_getsockopt, (int)(int64_t)a[0], llevel, lopt, guest_ptr(a[3]), &sl);
            if (r < 0) { ret_err(cpu, errno); break; }
            ocerz_st(a[4], 4, (uint64_t)sl);
            ret_ok(cpu, 0);
            break;
        }
        case 134: {            /* shutdown(fd, how) */
            int r = (int)syscall(SYS_shutdown, (int)(int64_t)a[0], (int)a[1]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 362: {            /* kqueue() */
            int slot = -1;
            for (int i = 0; i < OKQ_MAX; i++)
                if (!g_kq[i].used) { slot = i; break; }
            if (slot < 0) { ret_err(cpu, EMFILE); break; }
            int ep = epoll_create1(EPOLL_CLOEXEC);
            if (ep < 0) { ret_err(cpu, errno); break; }
            memset(&g_kq[slot], 0, sizeof g_kq[slot]);
            g_kq[slot].used = 1;
            g_kq[slot].epfd = ep;
            ret_ok(cpu, (uint64_t)ep);
            break;
        }
        case 363: {            /* kevent(kq, changelist, nchanges, eventlist, nevents, timeout) */
            struct okq *k = okq_get((int)(int64_t)a[0]);
            if (!k) { ret_err(cpu, EBADF); break; }
            int r = okq_kevent_run(k, a[1], (int)(int64_t)a[2], a[3], (int)(int64_t)a[4], 32, 0, a[5]);
            if (r < 0) { ret_err(cpu, -r); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 369: {            /* kevent64(kq, changelist, nchanges, eventlist, nevents, flags, timeout)
                                   -- struct kevent64_s is 48 bytes (ext[2] after udata), the
                                   timeout is the seventh argument on the stack at [rsp+8] */
            struct okq *k = okq_get((int)(int64_t)a[0]);
            if (!k) { ret_err(cpu, EBADF); break; }
            uint64_t timeout = ocerz_ld(cpu->gpr[OCERZ_RSP] + 8, 8);
            int r = okq_kevent_run(k, a[1], (int)(int64_t)a[2], a[3], (int)(int64_t)a[4], 48,
                                   (a[5] & 0x1) != 0 /* KEVENT_FLAG_IMMEDIATE */, timeout);
            if (r < 0) { ret_err(cpu, -r); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 34: {             /* chflags(path, flags): Darwin's BSD file flags
                                   (UF_*, SF_*) have no Linux meaning; accept when
                                   the path exists so a "clear flags" call works */
            const char *p = (const char *)guest_ptr(a[0]);
            if (!p || access(p, F_OK) != 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 35: {             /* fchflags(fd, flags) */
            if (fcntl((int)(int64_t)a[0], F_GETFL) < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 36:               /* sync() */
            sync();
            ret_ok(cpu, 0);
            break;
        case 131: {            /* flock(fd, op) -- LOCK_SH/EX/NB/UN are the same
                                   numbers on Darwin and Linux */
            int r = (int)syscall(SYS_flock, (int)(int64_t)a[0], (int)a[1]);
            if (r < 0) { ret_err(cpu, errno); break; }
            ret_ok(cpu, 0);
            break;
        }
        case 120:              /* readv(fd, iov, iovcnt) */
        case 121: {            /* writev(fd, iov, iovcnt) -- struct iovec is the
                                   same 16 bytes ({void *base; size_t len}) on
                                   Darwin x86_64 and Linux aarch64; the base
                                   pointers are guest addresses */
            int is_write = num == 121;
            int fd = (int)(int64_t)a[0];
            uint64_t giov = a[1];
            int cnt = (int)(int64_t)a[2];
            if (cnt < 0 || cnt > 1024) { ret_err(cpu, EINVAL); break; }
            struct iovec siov[16];
            struct iovec *iovp = siov;
            if (cnt > 16) {
                iovp = (struct iovec *)malloc(sizeof(struct iovec) * (size_t)cnt);
                if (!iovp) { ret_err(cpu, ENOMEM); break; }
            }
            for (int i = 0; i < cnt; i++) {
                uint64_t e = giov + (uint64_t)i * 16;
                uint64_t base = ocerz_ld(e, 8);
                uint64_t len = ocerz_ld(e + 8, 8);
                iovp[i].iov_base = base ? guest_ptr(base) : NULL;
                iovp[i].iov_len = (size_t)len;
            }
            long r = syscall(is_write ? SYS_writev : SYS_readv, fd, iovp, cnt);
            int e = errno;
            if (iovp != siov) free(iovp);
            if (r < 0) { ret_err(cpu, e); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 28:               /* sendmsg(fd, msg, flags) */
        case 27: {             /* recvmsg(fd, msg, flags) -- Darwin's msghdr layout */
            /* Darwin x86_64 struct msghdr (48 bytes): msg_name(8) 0,
               msg_namelen(4) 8, pad 12, msg_iov(8) 16, msg_iovlen(4) 24, pad 28,
               msg_control(8) 32, msg_controllen(4) 40, msg_flags(4) 44.
               Linux aarch64 (56 bytes): msg_name 0, namelen 8, pad 12,
               msg_iov 16, msg_iovlen(size_t) 24, msg_control 32,
               msg_controllen(size_t) 40, msg_flags 48.  struct iovec is the
               same 16 bytes on both ({base, len}), so only the base pointers
               need the guest-to-host view. */
            int is_recv = num == 27;
            uint64_t gm = a[1];
            if (!gm || !ocerz_addr_readable(gm + 48)) { ret_err(cpu, EFAULT); break; }
            uint64_t gname = ocerz_ld(gm, 8);
            uint32_t gnamelen = (uint32_t)ocerz_ld(gm + 8, 4);
            uint64_t giov = ocerz_ld(gm + 16, 8);
            uint32_t giovlen = (uint32_t)ocerz_ld(gm + 24, 4);
            uint64_t gctl = ocerz_ld(gm + 32, 8);
            uint32_t gctllen = (uint32_t)ocerz_ld(gm + 40, 4);
            struct iovec siov[16];
            struct iovec *iovp = siov;
            if (giovlen > 16) {
                iovp = (struct iovec *)malloc(sizeof(struct iovec) * giovlen);
                if (!iovp) { ret_err(cpu, ENOMEM); break; }
            }
            for (uint32_t i = 0; i < giovlen; i++) {
                uint64_t e = giov + (uint64_t)i * 16;
                uint64_t base = ocerz_ld(e, 8);
                uint64_t len = ocerz_ld(e + 8, 8);
                iovp[i].iov_base = base ? guest_ptr(base) : NULL;
                iovp[i].iov_len = (size_t)len;
            }
            struct sockaddr_storage ss;
            socklen_t sl = 0;
            struct sockaddr *sa = NULL;
            if (gname && gnamelen) {
                int e = sockaddr_to_host(gname, (int)gnamelen, &ss, &sl);
                if (e) { if (iovp != siov) free(iovp); ret_err(cpu, e); break; }
                sa = (struct sockaddr *)&ss;
            }
            struct msghdr hm;
            memset(&hm, 0, sizeof hm);
            hm.msg_name = sa;
            hm.msg_namelen = sa ? sl : 0;
            hm.msg_iov = iovp;
            hm.msg_iovlen = giovlen;
            hm.msg_control = (gctl && gctllen) ? guest_ptr(gctl) : NULL;
            hm.msg_controllen = gctl ? gctllen : 0;
            long r = syscall(is_recv ? SYS_recvmsg : SYS_sendmsg, (int)(int64_t)a[0], &hm, (int)a[2]);
            int e = errno;
            if (r >= 0 && is_recv) {
                if (gname && sa) {
                    sockaddr_to_guest(gname, (int)gnamelen, sa, hm.msg_namelen);
                    ocerz_st(gm + 8, 4, (uint64_t)hm.msg_namelen);
                }
                ocerz_st(gm + 44, 4, (uint64_t)(uint32_t)hm.msg_flags);
                if (gctl)
                    ocerz_st(gm + 40, 4, (uint64_t)(uint32_t)hm.msg_controllen);
            }
            if (iovp != siov) free(iovp);
            if (r < 0) { ret_err(cpu, e); break; }
            ret_ok(cpu, (uint64_t)r);
            break;
        }
        case 360:              /* bsdthread_create(func, funarg, stack, pth, flags) */
            return android_bsdthread_create(vm, cpu, a);
        case 366:              /* bsdthread_register(pthread_start, ...) */
            return android_bsdthread_register(cpu, a);
        case 361:              /* bsdthread_terminate */
            return android_bsdthread_terminate(vm, cpu, a);
        default:
            ret_err(cpu, ENOSYS);
            break;
        }
        return OCERZ_STEP_OK;
    }

    if (class == 1) {          /* Mach traps: the few a program hits before its first ObjC send */
        /* There is no Mach IPC on Android: ports are numbers that nobody can
         * send to.  The calls a start-up path makes anyway (thread_self,
         * task_self, host_self, reply port, the port bookkeeping of a
         * deallocate or mod_refs, mach_msg's send and receive) answer the
         * way Machlator's own shims do (runtime/frameworks/darwin_compat_shims.cpp):
         * success with a name, MACH_SEND_INVALID_DEST for a send, and
         * MACH_RCV_TIMED_OUT for a receive with a timeout.  The return value is
         * a kern_return_t in rax with only AF set, not errno in a flag. */
        uint64_t kr = 0;   /* KERN_SUCCESS */
        uint64_t ret = 0;
        int has_ret = 0;
        switch (num) {
        case 26:   /* mach_reply_port */
        case 50:   /* thread_get_special_reply_port */
        case 27:   /* thread_self_trap */
            ret = (uint64_t)(uint32_t)(int)syscall(SYS_gettid); has_ret = 1; break;
        case 28:   /* task_self_trap */
        case 29:   /* host_self_trap */
            ret = 0x0b03; has_ret = 1; break;
        case 16: { /* mach_port_allocate(task, right, name*) */
            if (a[2]) ocerz_st(a[2], 4, 0x1103 + (uint64_t)(uint32_t)(int)syscall(SYS_gettid));
            kr = 0; break;
        }
        case 18:   /* mach_port_deallocate */
        case 19:   /* mach_port_mod_refs */
        case 33:   /* semaphore_signal_trap */
        case 34:   /* semaphore_signal_all_trap */
        case 36:   /* semaphore_wait_trap */
        case 37:   /* semaphore_wait_signal_trap */
        case 38:   /* semaphore_timedwait_trap */
        case 59:   /* swtch_pri */
        case 60:   /* swtch */
        case 61:   /* thread_switch */
        case 76:   /* mach_port_type_trap */
        case 77:   /* mach_port_request_notification_trap */
        case 90:   /* mach_wait_until_trap */
            kr = 0; break;
        case 89: { /* mach_timebase_info_trap: numer/denom = 1, i.e. nanoseconds */
            if (a[0]) {
                ocerz_st(a[0], 4, 1);
                ocerz_st(a[0] + 4, 4, 1);
            }
            kr = 0; break;
        }
        case 31:   /* mach_msg_trap */
        case 47:   /* mach_msg2_trap */
            kr = (a[1] & 0x2) && (a[1] & 0x1) ? 0x10000003u  /* MACH_SEND_INVALID_DEST */
               : (a[1] & 0x2) ? 0x10004003u                    /* MACH_RCV_TIMED_OUT */
               : 0;                                            /* a send: dropped */
            break;
        case 46: { /* pid_for_task(task, pid*) */
            if (a[1]) ocerz_st(a[1], 4, (uint64_t)(uint32_t)getpid());
            kr = 0; break;
        }
        case 43:   /* mach_generate_activity_id(task, count, id*) */
            if (a[2]) ocerz_st(a[2], 4, 1);
            kr = 0; break;
        case 44:   /* task_name_for_pid */
        case 45:   /* task_for_pid */
            kr = 5; break;   /* KERN_FAILURE */
        default:
            kr = 5; break;   /* KERN_FAILURE */
        }
        sysret_flags(cpu, OCERZ_AF);
        cpu->gpr[OCERZ_RAX] = has_ret ? ret : kr;
        return OCERZ_STEP_OK;
    }

    if (class == 3) {          /* the ABI bridge: call a native arm64 function */
        int rc = ocerz_android_bridge_call(num, cpu);
        if (rc == OCERZ_EUNSUP) {
            ret_err(cpu, ENOSYS);
            return OCERZ_STEP_OK;
        }
        return rc;
    }

    ret_err(cpu, ENOSYS);
    return OCERZ_STEP_OK;
}

/* ---- threads -------------------------------------------------------------- *
 * Darwin's threads start through bsdthread_create(360) after the program has
 * called bsdthread_register(366) with the address of its pthread start
 * routine.  A freestanding x86 program that makes raw syscalls does not call
 * either: it can use the same two calls, or clone(2) - which Android has but
 * the guest's Darwin ABI does not.  So the two Darwin calls are what we
 * implement, and a program that follows the Darwin convention gets threads.
 *
 * The new host thread runs ocerz_vm_run_cpu with a fresh guest CPU: its rip is
 * the pthread start routine the program registered, and the Darwin argument
 * registers are laid out the way libSystem's _pthread_start expects:
 *   rdi = the pthread_t block, rsi = 0, rdx = func, rcx = funarg,
 *   r8  = stack, r9 = flags.
 * That is what src/syscall.c does on macOS (sys_bsdthread_create); this is the
 * same thing without the workqueue side.
 */

static uint64_t g_android_pthread_start;
static int g_android_thread_seq;

struct android_worker {
    OcerzVM *vm;
    OcerzCPU cpu;
};

static void android_thr_del(OcerzCPU *cpu);
static void android_thr_add(uint64_t pth, OcerzCPU *cpu);

static void *android_worker_entry(void *p)
{
    struct android_worker *w = (struct android_worker *)p;
    ocerz_jit_thread_appears(w->vm);
    ocerz_vm_run_cpu(w->vm, &w->cpu);
    android_thr_del(&w->cpu);
    free(w);
    return NULL;
}

static void android_fresh_thread_state(OcerzCPU *c)
{
    c->suspend_count = 0;
    c->susp_parked = 0;
    c->susp_host = 0;
    c->susp_have_gpr = 0;
    c->block_since_ns = 0;
    c->block_started_ns = 0;
    c->block_nokick = 0;
    c->unix_gs_base = 0;
}

static int android_bsdthread_register(OcerzCPU *cpu, const uint64_t a[6])
{
    __atomic_store_n(&g_android_pthread_start, a[0], __ATOMIC_RELEASE);
    /* the feature word libSystem expects; no workqueue here */
    ret_ok(cpu, 0x4000005full);
    return OCERZ_STEP_OK;
}

static int android_bsdthread_create(OcerzVM *vm, OcerzCPU *cpu, const uint64_t a[6])
{
    uint64_t func = a[0], funarg = a[1], stack = a[2], pth = a[3], flags = a[4];
    uint64_t start = __atomic_load_n(&g_android_pthread_start, __ATOMIC_ACQUIRE);
    if (!start) {
        ret_err(cpu, ENOSYS);   /* program never called bsdthread_register */
        return OCERZ_STEP_OK;
    }
    struct android_worker *w = (struct android_worker *)calloc(1, sizeof *w);
    if (!w) {
        ret_err(cpu, ENOMEM);
        return OCERZ_STEP_OK;
    }
    w->vm = vm;
    w->cpu = *cpu;
    android_fresh_thread_state(&w->cpu);
    w->cpu.ras_top = 0;
    memset(w->cpu.ras, 0, sizeof w->cpu.ras);
    w->cpu.terminated = 0;
    w->cpu.cpu_number = 1 + (__atomic_fetch_add((int *)&g_android_thread_seq, 1, __ATOMIC_SEQ_CST) & 0xff);
    w->cpu.rip = start;
    w->cpu.gpr[OCERZ_RSP] = stack;
    w->cpu.gpr[OCERZ_RDI] = pth;
    w->cpu.gpr[OCERZ_RSI] = 0;
    w->cpu.gpr[OCERZ_RDX] = func;
    w->cpu.gpr[OCERZ_RCX] = funarg;
    w->cpu.gpr[OCERZ_R8] = stack;
    w->cpu.gpr[OCERZ_R9] = flags | 0x10000000ull;
    w->cpu.gs_base = pth + 0xe0;
    w->cpu.sig_altstack_sp = 0;
    w->cpu.sig_altstack_size = 0;
    w->cpu.sig_pending = 0;
    w->cpu.sig_stop_n = 0;
    w->cpu.sig_on_stack = 0;
    w->cpu.sig_last_fault = 0;
    w->cpu.sig_repeat = 0;
    ocerz_st(pth + 0xe0, 8, pth);   /* the thread's self pointer in its TSD */

    ocerz_jit_thread_appears(vm);   /* a second guest thread: adaptive goes ordered */

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16ull * 1024 * 1024);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    int rc = pthread_create(&th, &attr, android_worker_entry, w);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        free(w);
        ret_err(cpu, ENOMEM);
        return OCERZ_STEP_OK;
    }
    android_thr_add(pth, &w->cpu);
    ret_ok(cpu, pth);
    return OCERZ_STEP_OK;
}

static int android_bsdthread_terminate(OcerzVM *vm, OcerzCPU *cpu, const uint64_t a[6])
{
    (void)vm; (void)a;
    /* Only this thread ends: the run loop leaves when cpu->terminated is set,
       and the host thread returns from ocerz_vm_run_cpu.  (OCERZ_STEP_EXIT
       would end the whole VM, which is what a process exit does.) */
    cpu->terminated = 1;
    return OCERZ_STEP_OK;
}
