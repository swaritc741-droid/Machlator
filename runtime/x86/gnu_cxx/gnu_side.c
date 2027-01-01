// What GNU's C++ library asks of the C library on Linux and macOS does otherwise: here, in the program's own code, on top
// of the functions macOS has. One locale, "C": that library knew no other on a Mac either.
#include <stddef.h>
#include <stdarg.h>

typedef struct FILE FILE;
typedef unsigned long u64;
int* __error(void);
void abort(void) __attribute__((noreturn));
void __assert_rtn(const char* func, const char* file, int line, const char* what) __attribute__((noreturn));
void* memcpy(void*, const void*, size_t);
void* memset(void*, int, size_t);
size_t strlen(const char*);
int strcmp(const char*, const char*);
char* strcpy(char*, const char*);
char* strerror(int);
int vfprintf(FILE*, const char*, va_list);
unsigned long strtoul(const char*, char**, int);
double strtod(const char*, char**);
float strtof(const char*, char**);
long double strtold(const char*, char**);
size_t strftime(char*, size_t, const char*, const void*);
size_t wcsftime(int*, size_t, const int*, const void*);
int wcscmp(const int*, const int*);
size_t wcslen(const int*);
size_t mbsrtowcs(int*, const char**, size_t, void*);
int usleep(unsigned);

/* An exception came out of a function that must not throw: GNU's compiler calls this one with it. */
void* __cxa_begin_catch(void*);
void _ZSt9terminatev(void) __attribute__((noreturn));
void __cxa_call_terminate(void* exception);
void __cxa_call_terminate(void* exception)
{
    if (exception)
        __cxa_begin_catch(exception);
    _ZSt9terminatev();
}

int* __errno_location(void) { return __error(); }
void __assert_fail(const char* what, const char* file, unsigned line, const char* func) { __assert_rtn(func, file, (int)line, what); }
void* __memcpy_chk(void* d, const void* s, size_t n, size_t room) { return n > room ? (abort(), d) : memcpy(d, s, n); }
void* __memset_chk(void* d, int c, size_t n, size_t room) { return n > room ? (abort(), d) : memset(d, c, n); }
int* __wmemset_chk(int* d, int c, size_t n, size_t room) {
    if (n > room) abort();
    for (size_t i = 0; i < n; ++i) d[i] = c;
    return d;
}
size_t __mbsrtowcs_chk(int* d, const char** s, size_t n, void* state, size_t room) { return n > room ? (abort(), 0) : mbsrtowcs(d, s, n, state); }
int __fprintf_chk(FILE* f, int flag, const char* format, ...) {
    va_list args;
    (void)flag;
    va_start(args, format);
    const int n = vfprintf(f, format, args);
    va_end(args);
    return n;
}
unsigned long __isoc23_strtoul(const char* s, char** end, int base) { return strtoul(s, end, base); }
char* strerror_r(int e, char* buf, size_t n) { (void)buf; (void)n; return strerror(e); }
char __libc_single_threaded = 0;

// locks and once: the library's own are zeroes, which are no mutex on macOS
int pthread_mutex_lock(void* m) {
    volatile int* at = (volatile int*)m;
    for (int tries = 0; __sync_lock_test_and_set(at, 1); ++tries) {
        while (*at) {
            if (++tries > 200) usleep(50);
            else __builtin_ia32_pause();
        }
    }
    return 0;
}
int pthread_mutex_unlock(void* m) { __sync_lock_release((volatile int*)m); return 0; }
int pthread_once(volatile int* once, void (*run)(void)) {
    while (*once != 2) {
        if (__sync_bool_compare_and_swap(once, 0, 1)) {
            run();
            __sync_synchronize();
            *once = 2;
        } else if (*once == 1) usleep(50);
    }
    return 0;
}
int mac_key_create(u64* key, void (*gone)(void*)) __asm__("mac$pthread_key_create");
int mac_key_delete(u64 key) __asm__("mac$pthread_key_delete");
void* mac_getspecific(u64 key) __asm__("mac$pthread_getspecific");
int mac_setspecific(u64 key, const void* value) __asm__("mac$pthread_setspecific");
int pthread_key_create(unsigned* key, void (*gone)(void*)) {
    u64 made = 0;
    const int bad = mac_key_create(&made, gone);
    *key = (unsigned)made;
    return bad;
}
int pthread_key_delete(unsigned key) { return mac_key_delete(key); }
void* pthread_getspecific(unsigned key) { return mac_getspecific(key); }
int pthread_setspecific(unsigned key, const void* value) { return mac_setspecific(key, value); }

// struct stat of macOS: st_mode at 4, st_size at 96
int mac_fstat(int fd, void* st) __asm__("fstat$INODE64");
long long mac_file_size(int fd) {
    long st[32];
    if (mac_fstat(fd, st) != 0 || (((unsigned short*)st)[2] & 0170000) != 0100000) return -1;
    return st[12];
}

// The locale: ctype<char> takes its tables straight out of the structure.
struct Locale {
    const void* data[13];
    const unsigned short* kind;
    const int* lower;
    const int* upper;
    const char* names[13];
};
static unsigned short kinds[384];
static int lowers[384], uppers[384];
static struct Locale c_locale = {.kind = kinds + 128, .lower = lowers + 128, .upper = uppers + 128,
                                 .names = {"C", "C", "C", "C", "C", "C", "C", "C", "C", "C", "C", "C", "C"}};
enum { UPPER = 0x100, LOWER = 0x200, ALPHA = 0x400, DIGIT = 0x800, XDIGIT = 0x1000, SPACE = 0x2000, PRINT = 0x4000,
       GRAPH = 0x8000, BLANK = 1, CNTRL = 2, PUNCT = 4, ALNUM = 8 };
__attribute__((constructor(101))) static void fill_tables(void) {
    for (int i = -128; i < 256; ++i) {
        const int up = i >= 'A' && i <= 'Z', low = i >= 'a' && i <= 'z', digit = i >= '0' && i <= '9';
        int k = 0;
        if (up) k |= UPPER | ALPHA | ALNUM;
        if (low) k |= LOWER | ALPHA | ALNUM;
        if (digit) k |= DIGIT | ALNUM;
        if (digit || (i >= 'A' && i <= 'F') || (i >= 'a' && i <= 'f')) k |= XDIGIT;
        if (i == ' ' || (i >= 9 && i <= 13)) k |= SPACE;
        if (i == ' ' || i == 9) k |= BLANK;
        if (i >= 32 && i < 127) k |= PRINT;
        if (i > 32 && i < 127) k |= GRAPH;
        if (i > 32 && i < 127 && !up && !low && !digit) k |= PUNCT;
        if ((i >= 0 && i < 32) || i == 127) k |= CNTRL;
        kinds[i + 128] = (unsigned short)k;
        lowers[i + 128] = up ? i + 32 : i;
        uppers[i + 128] = low ? i - 32 : i;
    }
}
struct Locale* __newlocale(int mask, const char* name, struct Locale* base) {
    (void)mask; (void)base;
    return !name || !name[0] || !strcmp(name, "C") || !strcmp(name, "POSIX") ? &c_locale : 0;
}
struct Locale* __duplocale(struct Locale* l) { return l; }
void __freelocale(struct Locale* l) { (void)l; }
struct Locale* __uselocale(struct Locale* l) { (void)l; return &c_locale; }
char* setlocale(int what, const char* name) { (void)what; return !name || __newlocale(0, name, 0) ? (char*)"C" : 0; }
size_t __ctype_get_mb_cur_max(void) { return 4; }

const char* __nl_langinfo_l(int item, struct Locale* l) {
    static const char* const time[] = {
        "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat",
        "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday",
        "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
        "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December",
        "AM", "PM", "%a %b %e %H:%M:%S %Y", "%m/%d/%y", "%H:%M:%S", "%I:%M:%S %p"};
    (void)l;
    if (item == 14) return "ANSI_X3.4-1968";   // CODESET
    if (item == 0x10000) return ".";           // RADIXCHAR
    const unsigned at = (unsigned)item - 0x20000u;
    return at < sizeof(time) / sizeof(time[0]) ? time[at] : "";
}
// a class of characters is the bit it has in the table
static const struct { const char* name; unsigned bit; } classes[] = {
    {"upper", UPPER}, {"lower", LOWER}, {"alpha", ALPHA}, {"digit", DIGIT}, {"xdigit", XDIGIT}, {"space", SPACE},
    {"print", PRINT}, {"graph", GRAPH}, {"blank", BLANK}, {"cntrl", CNTRL}, {"punct", PUNCT}, {"alnum", ALNUM}};
u64 __wctype_l(const char* name, struct Locale* l) {
    (void)l;
    for (unsigned i = 0; i < sizeof(classes) / sizeof(classes[0]); ++i)
        if (!strcmp(classes[i].name, name)) return classes[i].bit;
    return 0;
}
int __iswctype_l(unsigned c, u64 kind, struct Locale* l) { (void)l; return c < 128 ? kinds[c + 128] & (int)kind : 0; }
unsigned __towlower_l(unsigned c, struct Locale* l) { (void)l; return c < 128 ? (unsigned)lowers[c + 128] : c; }
unsigned __towupper_l(unsigned c, struct Locale* l) { (void)l; return c < 128 ? (unsigned)uppers[c + 128] : c; }
double __strtod_l(const char* s, char** end, struct Locale* l) { (void)l; return strtod(s, end); }
float __strtof_l(const char* s, char** end, struct Locale* l) { (void)l; return strtof(s, end); }
long double strtold_l(const char* s, char** end, struct Locale* l) { (void)l; return strtold(s, end); }
int __strcoll_l(const char* a, const char* b, struct Locale* l) { (void)l; return strcmp(a, b); }
int __wcscoll_l(const int* a, const int* b, struct Locale* l) { (void)l; return wcscmp(a, b); }
size_t __strxfrm_l(char* d, const char* s, size_t n, struct Locale* l) {
    const size_t len = strlen(s);
    (void)l;
    if (n > len) memcpy(d, s, len + 1);
    return len;
}
size_t __wcsxfrm_l(int* d, const int* s, size_t n, struct Locale* l) {
    const size_t len = wcslen(s);
    (void)l;
    if (n > len) memcpy(d, s, 4 * (len + 1));
    return len;
}
size_t __strftime_l(char* d, size_t n, const char* f, const void* tm, struct Locale* l) { (void)l; return strftime(d, n, f, tm); }
size_t __wcsftime_l(int* d, size_t n, const int* f, const void* tm, struct Locale* l) { (void)l; return wcsftime(d, n, f, tm); }

// message catalogues and conversions between character sets: none
char* gettext(const char* s) { return (char*)s; }
char* dgettext(const char* domain, const char* s) { (void)domain; return (char*)s; }
char* bindtextdomain(const char* domain, const char* dir) { (void)domain; return (char*)dir; }
char* bind_textdomain_codeset(const char* domain, const char* set) { (void)domain; return (char*)set; }
void* iconv_open(const char* to, const char* from) { (void)to; (void)from; *__error() = 22; return (void*)-1; }
int iconv_close(void* c) { (void)c; return 0; }
size_t iconv(void* c, char** in, size_t* nin, char** out, size_t* nout) { (void)c; (void)in; (void)nin; (void)out; (void)nout; *__error() = 22; return (size_t)-1; }
void* __dso_handle __attribute__((visibility("hidden"))) = &__dso_handle;
