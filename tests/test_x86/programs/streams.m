// What Feral's ports ask of the system before they show anything (Sleeping Dogs, Rise of the Tomb Raider, Deus Ex: Mankind
// Divided, 2026-12-30): a download through CFNetwork's streams with the program turning Carbon's event loop until it is told
// of the end, a web view it writes into, and a crash reporter that stops every thread of the program.
#include "bench.h"
#define nil ((id)0)
typedef unsigned char Boolean;
typedef struct { double x, y; } CGPoint;
typedef struct { double width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;
@class NSString;
__attribute__((objc_root_class)) @interface NSObject { Class isa; }
+ (id)alloc; + (id)new; - (id)init; - (void)release;
@end
@interface NSString : NSObject
+ (id)stringWithUTF8String:(const char*)s; - (const char*)UTF8String; - (long)integerValue;
@end
@interface NSURL : NSObject
+ (id)URLWithString:(NSString*)s; + (id)fileURLWithPath:(NSString*)s;
@end
@interface NSData : NSObject
+ (id)dataWithBytes:(const void*)p length:(size_t)n; - (const void*)bytes; - (size_t)length;
@end
@interface NSDictionary : NSObject
- (id)objectForKey:(id)k; - (size_t)count;
@end
@interface NSError : NSObject
- (long)code; - (NSString*)domain;
@end
@interface NSNumber : NSObject
- (long long)longLongValue;
@end
@interface WebView : NSObject
- (id)initWithFrame:(CGRect)r frameName:(NSString*)f groupName:(NSString*)g;
@end

typedef struct { long version; void* info; void* (*retain)(void*); void (*release)(void*); void* (*copy)(void*); } Context;
typedef void (*Told)(void* stream, uint64_t event, void* info);
void CFRelease(const void*);
void* CFHTTPMessageCreateRequest(void*, id method, id url, id version);
void* CFHTTPMessageCreateEmpty(void*, Boolean request);
void* CFHTTPMessageCreateResponse(void*, long status, id reason, id version);
void* CFHTTPMessageCreateCopy(void*, void*);
Boolean CFHTTPMessageAppendBytes(void*, const uint8_t*, long);
void CFHTTPMessageSetBody(void*, id data);
id CFHTTPMessageCopyBody(void*);
void CFHTTPMessageSetHeaderFieldValue(void*, id name, id value);
id CFHTTPMessageCopyHeaderFieldValue(void*, id name);
id CFHTTPMessageCopyAllHeaderFields(void*);
long CFHTTPMessageGetResponseStatusCode(void*);
id CFHTTPMessageCopyResponseStatusLine(void*);
id CFHTTPMessageCopySerializedMessage(void*);
Boolean CFHTTPMessageIsHeaderComplete(void*);
Boolean CFHTTPMessageIsRequest(void*);
extern id kCFHTTPVersion1_1, kCFStreamPropertyHTTPShouldAutoredirect, kCFStreamPropertyHTTPResponseHeader, kCFRunLoopCommonModes,
    kCFRunLoopDefaultMode, kCFStreamPropertyFileCurrentOffset, kCFBooleanTrue;
void* CFReadStreamCreateForHTTPRequest(void*, void* request);
void* CFReadStreamCreateWithFile(void*, id url);
void* CFWriteStreamCreateWithFile(void*, id url);
Boolean CFReadStreamOpen(void*);
Boolean CFWriteStreamOpen(void*);
void CFReadStreamClose(void*);
void CFWriteStreamClose(void*);
long CFReadStreamRead(void*, uint8_t*, long);
long CFWriteStreamWrite(void*, const uint8_t*, long);
long CFReadStreamGetStatus(void*);
Boolean CFReadStreamHasBytesAvailable(void*);
Boolean CFReadStreamSetClient(void*, uint64_t events, Told, Context*);
Boolean CFReadStreamSetProperty(void*, id name, id value);
id CFReadStreamCopyProperty(void*, id name);
id CFReadStreamCopyError(void*);
void CFReadStreamScheduleWithRunLoop(void*, void* loop, id mode);
void CFReadStreamUnscheduleFromRunLoop(void*, void* loop, id mode);
void* CFRunLoopGetCurrent(void);
int CFRunLoopRunInMode(id mode, double seconds, Boolean once);
double CFAbsoluteTimeGetCurrent(void);
id CFURLGetString(id url);
uint32_t CFStringConvertWindowsCodepageToEncoding(uint32_t);
uint32_t CFStringConvertIANACharSetNameToEncoding(id);
long CFStringGetBytes(id s, long from, long length, uint32_t encoding, uint8_t lossy, Boolean external, uint8_t* to, long room, long* used);

int ReceiveNextEvent(size_t count, const void* kinds, double timeout, Boolean take, void** event);
int SendEventToEventTarget(void* event, void* target);
void* GetEventDispatcherTarget(void);
void* GetMainEventLoop(void);
int InstallEventLoopTimer(void* loop, double first, double between, void (*)(void*, void*), void* data, void** out);
int RemoveEventLoopTimer(void*);
int SetEventLoopTimerNextFireTime(void*, double);
#pragma pack(push, 2)
typedef struct { uint32_t type; void* data; } AEDesc;
#pragma pack(pop)
short AECreateDesc(uint32_t type, const void* p, long n, AEDesc* out);
short AEGetDescData(const AEDesc*, void*, long);
long AEGetDescDataSize(const AEDesc*);
short AEDisposeDesc(AEDesc*);
unsigned char OSSpinLockTry(int*);
void OSSpinLockUnlock(int*);
char* gcvt(double, int, char*);
typedef struct { const char* name; int type, subtype, order; const char* text; } Arch;
const Arch* NXGetLocalArchInfo(void);

typedef void* pthread_t;
int pthread_create(pthread_t*, const void*, void* (*)(void*), void*);
int pthread_join(pthread_t, void**);
int usleep(unsigned);
int getpid(void);
int unlink(const char*);
int snprintf(char*, size_t, const char*, ...);
extern uint32_t mach_task_self_;
int task_threads(uint32_t task, uint32_t** list, uint32_t* count);
uint32_t mach_thread_self(void);
int thread_suspend(uint32_t);
int thread_resume(uint32_t);
int vm_deallocate(uint32_t, uintptr_t, uintptr_t);

static id str(const char* s) { return [NSString stringWithUTF8String:s]; }
static int same(id s, const char* want) { return s != nil && strcmp([s UTF8String], want) == 0; }

static void messages(void)
{
    void* m = CFHTTPMessageCreateRequest(NULL, str("POST"), [NSURL URLWithString:str("http://example.invalid/list?x=1")], kCFHTTPVersion1_1);
    check(m != NULL && CFHTTPMessageIsRequest(m), "a request");
    CFHTTPMessageSetHeaderFieldValue(m, str("User-Agent"), str("bench"));
    CFHTTPMessageSetHeaderFieldValue(m, str("X-Old"), str("1"));
    CFHTTPMessageSetHeaderFieldValue(m, str("x-old"), nil);
    check(same(CFHTTPMessageCopyHeaderFieldValue(m, str("user-agent")), "bench"), "a field is found however its name is written");
    check(CFHTTPMessageCopyHeaderFieldValue(m, str("X-Old")) == nil, "a field given no value is taken out");
    CFHTTPMessageSetBody(m, [NSData dataWithBytes:"abc" length:3]);
    id whole = CFHTTPMessageCopySerializedMessage(m);
    const char* p = (const char*)[whole bytes];
    size_t n = [whole length];
    check(n > 20 && strncmp(p, "POST ", 5) == 0 && memcmp(p + n - 7, "\r\n\r\nabc", 7) == 0, "as it goes over the wire");
    void* copy = CFHTTPMessageCreateCopy(NULL, m);
    CFHTTPMessageSetHeaderFieldValue(m, str("User-Agent"), str("other"));
    check(same(CFHTTPMessageCopyHeaderFieldValue(copy, str("User-Agent")), "bench"), "a copy stays as it was");
    CFRelease(copy);
    CFRelease(m);

    m = CFHTTPMessageCreateEmpty(NULL, 0);
    const char head[] = "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\nSet-A: 1\r\nset-a:  2\r\n", rest[] = "\r\nbody\r\n\r\nmore";
    check(CFHTTPMessageAppendBytes(m, (const uint8_t*)head, sizeof(head) - 1) && !CFHTTPMessageIsHeaderComplete(m), "half of an answer");
    check(CFHTTPMessageAppendBytes(m, (const uint8_t*)rest, sizeof(rest) - 1) && CFHTTPMessageIsHeaderComplete(m), "the other half");
    check(CFHTTPMessageGetResponseStatusCode(m) == 404 && same(CFHTTPMessageCopyResponseStatusLine(m), "HTTP/1.1 404 Not Found"), "its status");
    check([CFHTTPMessageCopyAllHeaderFields(m) count] == 2 && same(CFHTTPMessageCopyHeaderFieldValue(m, str("SET-A")), "1, 2"), "its fields, a repeated one joined");
    check([CFHTTPMessageCopyBody(m) length] == 12, "its body, empty lines and all");
    CFRelease(m);

    m = CFHTTPMessageCreateEmpty(NULL, 0);
    check(CFHTTPMessageAppendBytes(m, (const uint8_t*)"<plist>", 7) && CFHTTPMessageAppendBytes(m, (const uint8_t*)"</plist>", 8), "a body without a head is taken");
    check([CFHTTPMessageCopyBody(m) length] == 15, "and handed back whole");
    CFRelease(m);
}

static struct Heard {
    int opened, bytes, failed, ended, others, retained, released, over;
    char text[64];
    int got;
} g_heard;
static void* keep(void* p) { ((struct Heard*)p)->retained++; return p; }
static void leave(void* p) { ((struct Heard*)p)->released++; }
static void hear(void* stream, uint64_t event, void* info)
{
    struct Heard* h = info;
    if (event == 1) h->opened++;
    else if (event == 2) {
        h->bytes++;
        long n = CFReadStreamRead(stream, (uint8_t*)h->text + h->got, 5);
        if (n > 0) h->got += n;
    } else if (event == 8) h->failed++, h->over = 1;
    else if (event == 16) h->ended++, h->over = 1;
    else h->others++;
}
static void start_again(Context* c)
{
    memset(&g_heard, 0, sizeof(g_heard));
    memset(c, 0, sizeof(*c));
    c->info = &g_heard;
    c->retain = keep;
    c->release = leave;
}

static void files(void)
{
    char path[64];  // the variants of this program run side by side
    snprintf(path, sizeof(path), "/tmp/bench_stream_%d.txt", getpid());
    id url = [NSURL fileURLWithPath:str(path)];
    void* w = CFWriteStreamCreateWithFile(NULL, url);
    check(CFWriteStreamOpen(w) && CFWriteStreamWrite(w, (const uint8_t*)"seventeen letters", 17) == 17, "a file written through a stream");
    CFWriteStreamClose(w);
    CFRelease(w);

    Context c;
    start_again(&c);
    void* r = CFReadStreamCreateWithFile(NULL, url);
    check(CFReadStreamGetStatus(r) == 0 && !CFReadStreamHasBytesAvailable(r), "a stream not open yet");
    check(CFReadStreamSetClient(r, 0x1b, hear, &c) && g_heard.retained == 1, "a client, its data retained");
    void* loop = CFRunLoopGetCurrent();
    CFReadStreamScheduleWithRunLoop(r, loop, kCFRunLoopCommonModes);
    check(CFReadStreamOpen(r) && g_heard.opened == 0, "nothing is said before the loop turns");
    for (int i = 0; i < 50 && !g_heard.over; i++) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, 1);
    check(g_heard.opened == 1 && g_heard.bytes == 4 && g_heard.ended == 1 && g_heard.failed == 0 && g_heard.others == 0, "opened, bytes four times, the end");
    check(g_heard.got == 17 && memcmp(g_heard.text, "seventeen letters", 17) == 0, "the file's bytes in parts");
    check(CFReadStreamGetStatus(r) == 5, "a stream at its end");
    check([CFReadStreamCopyProperty(r, kCFStreamPropertyFileCurrentOffset) longLongValue] == 17, "where it stands");
    CFReadStreamUnscheduleFromRunLoop(r, loop, kCFRunLoopCommonModes);
    CFReadStreamClose(r);
    CFRelease(r);
    check(g_heard.released == 1, "the client's data released with the stream");
    unlink(path);

    r = CFReadStreamCreateWithFile(NULL, [NSURL fileURLWithPath:str("/tmp/no_such_file_here")]);
    check(!CFReadStreamOpen(r) && CFReadStreamGetStatus(r) == 7 && [CFReadStreamCopyError(r) code] == 2, "a file that is not there: ENOENT");
    CFRelease(r);
}

// The bench has no network: every request fails there. What counts is that the program is told, in its own loop.
static void download(void)
{
    void* m = CFHTTPMessageCreateRequest(NULL, str("GET"), [NSURL URLWithString:str("http://example.invalid/UpdateList.plist")], kCFHTTPVersion1_1);
    void* r = CFReadStreamCreateForHTTPRequest(NULL, m);
    CFRelease(m);
    Context c;
    start_again(&c);
    check(r != NULL && CFReadStreamSetProperty(r, kCFStreamPropertyHTTPShouldAutoredirect, kCFBooleanTrue), "a stream for a request");
    CFReadStreamSetClient(r, 0x1b, hear, &c);
    CFReadStreamScheduleWithRunLoop(r, CFRunLoopGetCurrent(), kCFRunLoopCommonModes);
    check(CFReadStreamOpen(r), "the request goes out");
    double until = CFAbsoluteTimeGetCurrent() + 20;
    void* event = NULL;
    while (!g_heard.over && CFAbsoluteTimeGetCurrent() < until) {
        while (ReceiveNextEvent(0, NULL, 0.05, 1, &event) == 0) {
            SendEventToEventTarget(event, GetEventDispatcherTarget());
            CFRelease(event);
        }
    }
    check(g_heard.failed == 1 && g_heard.ended == 0, "the loop of Carbon's events brings the failure");
    check(CFReadStreamGetStatus(r) == 7 && [CFReadStreamCopyError(r) code] < 0, "with an error of the network's");
    check(CFReadStreamCopyProperty(r, kCFStreamPropertyHTTPResponseHeader) == nil, "and no answer to look at");
    CFReadStreamClose(r);
    CFRelease(r);
    check(g_heard.released == 1, "its client's data released");
}

static int g_ticks;
static void* g_ticking;
static void tick(void* timer, void* data)
{
    if (timer == g_ticking && data == &g_ticks) g_ticks++;
}
static void events(void)
{
    void* event = &event;
    double from = CFAbsoluteTimeGetCurrent();
    check(ReceiveNextEvent(0, NULL, 0.0, 1, &event) == -9875 && event == NULL, "no event: the time is over at once");
    check(InstallEventLoopTimer(GetMainEventLoop(), 0.02, 0.02, tick, &g_ticks, &g_ticking) == 0, "a timer of the loop");
    while (g_ticks < 3 && CFAbsoluteTimeGetCurrent() < from + 10) ReceiveNextEvent(0, NULL, 0.05, 1, &event);
    check(g_ticks >= 3, "it goes on and on");
    check(SetEventLoopTimerNextFireTime(g_ticking, 3600) == 0, "it can be put off");
    int before = g_ticks;
    from = CFAbsoluteTimeGetCurrent();
    while (CFAbsoluteTimeGetCurrent() < from + 0.2) ReceiveNextEvent(0, NULL, 0.05, 1, &event);
    check(g_ticks <= before + 1, "and is quiet then");
    check(RemoveEventLoopTimer(g_ticking) == 0, "and taken away");
}

static void names(void)
{
    check(CFStringConvertWindowsCodepageToEncoding(1252) == 0x500 && CFStringConvertWindowsCodepageToEncoding(65001) == 0x08000100 &&
              CFStringConvertWindowsCodepageToEncoding(4711) == 0xffffffffu, "Windows' code pages");
    check(CFStringConvertIANACharSetNameToEncoding(str("UTF-8")) == 0x08000100, "a character set by its name");
    uint8_t out[8];
    long used = 0;
    check(CFStringGetBytes(str("\u20ac\u00e9A"), 0, 3, 0x500, '?', 0, out, 8, &used) == 3 && used == 3 && out[0] == 0x80 && out[1] == 0xe9 && out[2] == 'A',
          "text in Windows' Latin letters");
    check(same(CFURLGetString([NSURL URLWithString:str("http://a.invalid/b")]), "http://a.invalid/b"), "an address as text");
    AEDesc d;
    char back[4] = {0};
    check(sizeof(AEDesc) == 12 && AECreateDesc(0x54455854, "four", 4, &d) == 0 && AEGetDescDataSize(&d) == 4 && AEGetDescData(&d, back, 4) == 0 &&
              memcmp(back, "four", 4) == 0 && AEDisposeDesc(&d) == 0 && d.data == NULL, "a value of an Apple event");
    int lock = 0;
    check(OSSpinLockTry(&lock) && !OSSpinLockTry(&lock), "a spin lock taken once");
    OSSpinLockUnlock(&lock);
    check(OSSpinLockTry(&lock), "and again when it is free");
    char number[32];
    check(strcmp(gcvt(1.5, 6, number), "1.5") == 0, "a number as text");
#ifdef __x86_64__
    check(NXGetLocalArchInfo()->type == 0x01000007 && strcmp(NXGetLocalArchInfo()->name, "x86_64") == 0, "the processor");
#else
    check(NXGetLocalArchInfo()->type == 0x0100000c, "the processor");
#endif
}

// A page inside a window of the game's: the program's own view over WebKit's, with a place of its own to write to.
@interface Page : WebView { long mark_[20]; }
- (long)mark;
@end
@implementation Page
- (id)initWithFrame:(CGRect)r frameName:(NSString*)f groupName:(NSString*)g
{
    self = [super initWithFrame:r frameName:f groupName:g];
    mark_[19] = 4711;
    return self;
}
- (long)mark { return mark_[19]; }
@end

static volatile long g_stop, g_turns;
static uint32_t g_other;
static void* turn(void* p)
{
    g_other = mach_thread_self();
    while (!g_stop) {
        g_turns++;
        usleep(1000);
    }
    return p;
}
static int holds(const uint32_t* list, uint32_t n, uint32_t port)
{
    for (uint32_t i = 0; i < n; i++) {
        if (list[i] == port) return 1;
    }
    return 0;
}
static void threads(void)
{
    pthread_t t;
    uint32_t *list = NULL, n = 0;
    pthread_create(&t, NULL, turn, NULL);
    while (g_turns < 3) usleep(1000);
    check(task_threads(mach_task_self_, &list, &n) == 0 && holds(list, n, mach_thread_self()) && holds(list, n, g_other), "the program's threads");
    check(n == 2, "and no others: the system's are not its own");
    printf("     %u threads\n", n);
    // what a crash reporter does with them
    int stopped = 0;
    for (uint32_t i = 0; i < n; i++) stopped += list[i] != mach_thread_self() && thread_suspend(list[i]) == 0;
    long at = g_turns;
    usleep(50000);
    check(stopped == 1 && g_turns - at <= 1, "all but this one stand still");
    for (uint32_t i = 0; i < n; i++) {
        if (list[i] != mach_thread_self()) thread_resume(list[i]);
    }
    vm_deallocate(mach_task_self_, (uintptr_t)list, n * sizeof(uint32_t));
    at = g_turns;
    for (int i = 0; i < 200 && g_turns < at + 3; i++) usleep(5000);
    check(g_turns >= at + 3, "and go on");
    g_stop = 1;
    pthread_join(t, NULL);
    check(task_threads(mach_task_self_, &list, &n) == 0 && n == 1, "one that has ended is gone from the list");
}

int main(void)
{
    messages();
    files();
    download();
    events();
    names();
    CGRect r = {{0, 0}, {640, 480}};
    Page* page = [[Page alloc] initWithFrame:r frameName:nil groupName:nil];
    check(page != nil && [page mark] == 4711, "a web view the program writes into");
    threads();
    return finish();
}
