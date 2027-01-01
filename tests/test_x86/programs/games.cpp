// What single games asked for and did not get (0.6.61 - 0.6.63), each the way the game asks: the system's expat, iconv with
// Windows code sets, glob, memory at low addresses, a child program "uname", std::random_shuffle's numbers, a controller
// that is looked for once at the start.
#include "bench.h"
extern "C" {
#ifdef __x86_64__
#define INODE64(name) __asm__("_" name "$INODE64")
#else
#define INODE64(name)
#endif
int open(const char*, int, ...);
int close(int);
ssize_t read(int, void*, size_t);
ssize_t write(int, const void*, size_t);
int getpid(void);
int unlink(const char*);
int mkdir(const char*, unsigned short);
int rmdir(const char*);
int pipe(int*);
int dup2(int, int);
int fork(void);
int execvp(const char*, char* const*);
void _exit(int);
int waitpid(int, int*, int);
void* popen(const char*, const char*);
int pclose(void*);
size_t fread(void*, size_t, size_t, void*);
int* __error(void);
void* mmap(void*, size_t, int, int, int, long long);
int mprotect(void*, size_t, int);
int munmap(void*, size_t);
int pthread_create(void**, const void*, void* (*)(void*), void*);
int pthread_join(void*, void**);
typedef void (*Handler)(int);
Handler signal(int, Handler);
typedef void* posix_spawn_file_actions_t;
int posix_spawn_file_actions_init(posix_spawn_file_actions_t*);
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t*);
int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t*, int, int);
int posix_spawnp(int*, const char*, const posix_spawn_file_actions_t*, const void*, char* const*, char* const*);

typedef struct {
    size_t count;
    int matched;
    size_t offset;
    int flags;
    char** paths;
    void* fns[6];
} glob_t;
int glob(const char*, int, int (*)(const char*, int), glob_t*) INODE64("glob");
void globfree(glob_t*);

void* iconv_open(const char*, const char*);
size_t iconv(void*, char**, size_t*, char**, size_t*);
int iconv_close(void*);

typedef struct XML_ParserStruct* XML_Parser;
XML_Parser XML_ParserCreate(const char*);
void XML_ParserFree(XML_Parser);
void XML_SetUserData(XML_Parser, void*);
void XML_SetElementHandler(XML_Parser, void (*)(void*, const char*, const char**), void (*)(void*, const char*));
void XML_SetCharacterDataHandler(XML_Parser, void (*)(void*, const char*, int));
int XML_Parse(XML_Parser, const char*, int, int);
int XML_GetErrorCode(XML_Parser);
const char* XML_ErrorString(int);
unsigned long XML_GetCurrentLineNumber(XML_Parser);

typedef const void* CFTypeRef;
CFTypeRef CFStringCreateWithCString(const void*, const char*, uint32_t);
CFTypeRef CFNumberCreate(const void*, long, const void*);
CFTypeRef CFDictionaryCreate(const void*, const void**, const void**, long, const void*, const void*);
CFTypeRef CFArrayCreate(const void*, const void**, long, const void*);
extern const char kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks, kCFTypeArrayCallBacks;
void* CFRunLoopGetCurrent(void);
int CFRunLoopRunInMode(CFTypeRef, double, unsigned char);
void* IOHIDManagerCreate(const void*, uint32_t);
int IOHIDManagerOpen(void*, uint32_t);
void IOHIDManagerSetDeviceMatchingMultiple(void*, CFTypeRef);
void IOHIDManagerRegisterDeviceMatchingCallback(void*, void (*)(void*, int, void*, void*), void*);
void IOHIDManagerScheduleWithRunLoop(void*, void*, CFTypeRef);
CFTypeRef IOHIDDeviceGetProperty(void*, CFTypeRef);
void bench_pad_present(void);
}

namespace std {
inline namespace __1 {
class __rs_default {
public:
    ~__rs_default();
    unsigned operator()();
};
__rs_default __rs_get();
}  // namespace __1
}  // namespace std

// --- Torchlight II: CEGUI reads its layouts through expat
struct Layout {
    char log[512];
    int depth;
};
static void append(Layout* l, const char* s, int n)
{
    const size_t at = strlen(l->log);
    if (at + n + 1 < sizeof(l->log)) {
        memcpy(l->log + at, s, n);
        l->log[at + n] = 0;
    }
}
static void on_start(void* user, const char* name, const char** a)
{
    Layout* l = static_cast<Layout*>(user);
    l->depth++;
    append(l, "<", 1);
    append(l, name, strlen(name));
    for (; *a; ++a) {
        append(l, " ", 1);
        append(l, *a, strlen(*a));
    }
    append(l, ">", 1);
}
static void on_end(void* user, const char*) { static_cast<Layout*>(user)->depth--; }
static void on_text(void* user, const char* s, int n) { append(static_cast<Layout*>(user), s, n); }
static void test_expat()
{
    Layout l = {};
    XML_Parser p = XML_ParserCreate(nullptr);
    XML_SetUserData(p, &l);
    XML_SetElementHandler(p, on_start, on_end);
    XML_SetCharacterDataHandler(p, on_text);
    const char* doc = "<?xml version=\"1.0\"?><GUILayout><Window Type=\"A &amp; B\" Name='x'>t&#101;xt</Window></GUILayout>";
    check(XML_Parse(p, doc, strlen(doc), 1) == 1 && l.depth == 0, "expat reads a document");
    check(!strcmp(l.log, "<GUILayout><Window Type A & B Name x>text"), "its handlers are told what is in it");
    XML_ParserFree(p);
    p = XML_ParserCreate(nullptr);
    check(XML_Parse(p, "<a>\n</b>", 8, 1) == 0 && XML_GetErrorCode(p) == 7 && XML_GetCurrentLineNumber(p) == 2, "an error and its line");
    check(!strcmp(XML_ErrorString(7), "mismatched tag"), "the text of an error");
    XML_ParserFree(p);
}

// --- Borderlands 2: every name of the engine goes through CP1252
static void test_iconv()
{
    void* cd = iconv_open("CP1252", "UTF-32LE");
    check(cd != reinterpret_cast<void*>(-1), "iconv_open for a Windows code set");
    const uint32_t wide[] = {'N', 'o', 'n', 'e', 0x2122};
    char out[16] = {}, *op = out, *ip = reinterpret_cast<char*>(const_cast<uint32_t*>(wide));
    size_t il = sizeof(wide), ol = sizeof(out);
    check(iconv(cd, &ip, &il, &op, &ol) == 0 && il == 0 && !strcmp(out, "None\x99"), "a name of UTF-32 in CP1252");
    check(iconv_close(cd) == 0, "iconv_close");
    check(iconv_open("CP1252", "NO-SUCH-SET") == reinterpret_cast<void*>(-1) && *__error() == 22, "an unknown set is EINVAL");
}

// --- Gear Up: a list of files by a pattern
static void test_glob()
{
    // The variants of this program run at the same time.
    char dir[64], files[3][80], pattern[3][80];
    snprintf(dir, sizeof(dir), "/tmp/mlr_glob_%d", getpid());
    mkdir(dir, 0755);
    const char* const names[] = {"b.dylib", "a.dylib", "c.txt"}, *const kinds[] = {"*.dylib", "*.txt", "*.none"};
    for (int i = 0; i < 3; ++i) {
        snprintf(files[i], sizeof(files[i]), "%s/%s", dir, names[i]);
        snprintf(pattern[i], sizeof(pattern[i]), "%s/%s", dir, kinds[i]);
    }
    for (const char* f : files) close(open(f, 0x201, 0644));  // O_WRONLY | O_CREAT
    glob_t g;
    memset(&g, 0x55, sizeof(g));
    int r = glob(pattern[0], 0, nullptr, &g);
    check(r == 0 && g.count == 2 && g.matched == 2, "glob finds two files");
    check(r == 0 && !strcmp(g.paths[0], files[1]) && !strcmp(g.paths[1], files[0]) && !g.paths[2], "in order, by the names the program uses");
    r = glob(pattern[1], 1 /* APPEND */, nullptr, &g);
    check(r == 0 && g.count == 3 && g.matched == 1 && !strcmp(g.paths[2], files[2]), "GLOB_APPEND");
    globfree(&g);
    check(g.paths == nullptr && g.count == 0, "globfree");
    r = glob(pattern[2], 0, nullptr, &g);
    check(r == -3 && g.count == 0, "nothing found is GLOB_NOMATCH");
    globfree(&g);
    r = glob(pattern[2], 0x10 /* NOCHECK */, nullptr, &g);
    check(r == 0 && g.count == 1 && !strcmp(g.paths[0], pattern[2]), "GLOB_NOCHECK");
    globfree(&g);
    for (const char* f : files) unlink(f);
    rmdir(dir);
}

// --- Deponia: LuaJIT names its objects by 32-bit numbers and tries addresses until one is low enough
static void test_low_memory()
{
#ifdef __x86_64__
    const uintptr_t low = 1ul << 31;
    char* got[3] = {};
    int n = 0;
    for (uintptr_t hint = 0x2345000; n < 3 && hint < low; hint += 0x1000000) {
        void* p = mmap(reinterpret_cast<void*>(hint), 0x20000, 3, 0x1002, -1, 0);
        const uintptr_t a = reinterpret_cast<uintptr_t>(p);
        if (a >= 0x10000 && a + 0x20000 < low) got[n++] = static_cast<char*>(p);
        else if (p != reinterpret_cast<void*>(-1)) munmap(p, 0x20000);
    }
    check(n == 3, "memory below 2 GiB");
    if (n != 3) return;
    memset(got[0], 7, 0x20000);
    check(got[0][0x1FFFF] == 7 && got[1][0] == 0, "it can be written");
    check(mprotect(got[1], 0x10000, 1) == 0 && got[1][5] == 0 && mprotect(got[1], 0x10000, 3) == 0, "its protection can be changed");
    void* again = mmap(got[0], 0x20000, 3, 0x1002, -1, 0);
    check(again != got[0] && again != reinterpret_cast<void*>(-1) && got[0][3] == 7, "an address in use is a wish, not an order");
    munmap(again, 0x20000);
    check(munmap(got[0], 0x20000) == 0 && munmap(got[1], 0x20000) == 0 && munmap(got[2], 0x20000) == 0, "it can be given back");
    check(mprotect(got[0], 0x10000, 1) != 0, "what was given back is nobody's");
#endif
}

// --- ScourgeBringer: which system is it? asked of the program "uname"
static volatile int g_children;
static void on_child(int) { g_children = g_children + 1; }
static void test_uname()
{
    signal(20 /* SIGCHLD */, on_child);
    int ends[2], status = -1;
    char text[64] = {};
    check(pipe(ends) == 0, "pipe");
    int pid = fork();
    if (pid == 0) {
        dup2(ends[1], 1);
        char name[] = "uname";
        char* const args[] = {name, nullptr};
        execvp("uname", args);
        _exit(127);
    }
    close(ends[1]);
    check(pid > 0, "fork");
    check(read(ends[0], text, sizeof(text) - 1) == 7 && !strcmp(text, "Darwin\n"), "the child wrote its answer into the pipe");
    check(waitpid(pid, &status, 0) == pid && status == 0, "waitpid gives the child and its status");
    check(waitpid(pid, &status, 0) == -1 && *__error() == 10, "and only once (ECHILD)");
    check(g_children == 1, "SIGCHLD came");
    close(ends[0]);

    memset(text, 0, sizeof(text));
    void* f = popen("uname -s", "r");
    check(f && fread(text, 1, sizeof(text) - 1, f) == 7 && !strcmp(text, "Darwin\n") && pclose(f) == 0, "popen");

    memset(text, 0, sizeof(text));
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    check(pipe(ends) == 0, "pipe");
    posix_spawn_file_actions_adddup2(&actions, ends[1], 1);
    char name[] = "uname", how[] = "-m";
    char* const args[] = {name, how, nullptr};
    pid = 0;
    check(posix_spawnp(&pid, "uname", &actions, nullptr, args, nullptr) == 0 && pid > 0, "posix_spawnp");
    close(ends[1]);
    check(read(ends[0], text, sizeof(text) - 1) > 0 && waitpid(pid, &status, 0) == pid, "its answer and its end");
#ifdef __x86_64__
    check(!strcmp(text, "x86_64\n"), "an Intel program is told x86_64");
#else
    check(!strcmp(text, "arm64\n"), "a program for Apple silicon is told arm64");
#endif
    close(ends[0]);
    posix_spawn_file_actions_destroy(&actions);
}

// --- Gear Up: std::random_shuffle of libc++
static void test_shuffle()
{
    unsigned a, b;
    {
        std::__rs_default numbers = std::__rs_get();
        a = numbers();
        b = numbers();
    }
    check(a == 3499211612u && b == 581869302u, "the numbers behind std::random_shuffle (mt19937, unseeded)");
}

// --- Don't Starve Together: SDL looks for controllers from a thread of the game's, and the game counts them once
static int g_pads;
static void on_device(void*, int, void*, void* device)
{
    g_pads++;
    check(IOHIDDeviceGetProperty(device, CFStringCreateWithCString(nullptr, "Product", 0x08000100)) != nullptr, "the device has a name");
}
static void* look_for_pads(void*)
{
    CFTypeRef mode = CFStringCreateWithCString(nullptr, "SDLJoystick", 0x08000100);
    const int page = 1, usage = 5;
    const void* keys[] = {CFStringCreateWithCString(nullptr, "DeviceUsagePage", 0x08000100), CFStringCreateWithCString(nullptr, "DeviceUsage", 0x08000100)};
    const void* values[] = {CFNumberCreate(nullptr, 9, &page), CFNumberCreate(nullptr, 9, &usage)};
    const void* wanted[] = {CFDictionaryCreate(nullptr, keys, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};
    void* manager = IOHIDManagerCreate(nullptr, 0);
    check(IOHIDManagerOpen(manager, 0) == 0, "IOHIDManagerOpen");
    IOHIDManagerSetDeviceMatchingMultiple(manager, CFArrayCreate(nullptr, wanted, 1, &kCFTypeArrayCallBacks));
    IOHIDManagerRegisterDeviceMatchingCallback(manager, on_device, nullptr);
    IOHIDManagerScheduleWithRunLoop(manager, CFRunLoopGetCurrent(), mode);
    int runs = 0;
    while (CFRunLoopRunInMode(mode, 0, 1) == 4 && ++runs < 100) {}  // kCFRunLoopRunHandledSource
    return nullptr;
}
static void test_pad()
{
    bench_pad_present();
    void* thread;
    pthread_create(&thread, nullptr, look_for_pads, nullptr);
    pthread_join(thread, nullptr);
    check(g_pads == 1, "a player's controller is there when SDL looks for the first time");
}

extern "C" int main()
{
    test_expat();
    test_iconv();
    test_glob();
    test_low_memory();
    test_uname();
    test_shuffle();
    test_pad();
    return finish();
}
