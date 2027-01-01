// The message queue of a Feral game's thread: a timer 1000 years away in the thread's own run loop, set to "now" by whoever has
// a message for it. The timer's function stops the loop. A wait must sleep until then, not return at once.
#include "bench.h"
typedef struct _opaque_pthread_t* pthread_t;
int pthread_create(pthread_t*, const void*, void* (*)(void*), void*);
int pthread_join(pthread_t, void**);
int usleep(unsigned);
double CFAbsoluteTimeGetCurrent(void);
extern void* const kCFRunLoopDefaultMode;
extern void* const kCFRunLoopCommonModes;
extern void* const kCFAllocatorDefault;
void* CFRunLoopGetCurrent(void);
void* CFRunLoopGetMain(void);
int CFRunLoopRunInMode(const void*, double, unsigned char);
void CFRunLoopRun(void);
void CFRunLoopStop(void*);
struct context { long version; void* info; const void* (*retain)(const void*); void (*release)(const void*); void* (*describe)(const void*); };
void* CFRunLoopTimerCreate(void*, double, double, unsigned long, long, void (*)(void*, void*), struct context*);
void CFRunLoopAddTimer(void*, void*, const void*);
void CFRunLoopRemoveTimer(void*, void*, const void*);
unsigned char CFRunLoopContainsTimer(void*, void*, const void*);
void CFRunLoopTimerSetNextFireDate(void*, double);
double CFRunLoopTimerGetNextFireDate(void*);
void CFRunLoopTimerInvalidate(void*);
unsigned char CFRunLoopTimerIsValid(void*);
void CFRelease(const void*);
long CFGetRetainCount(const void*);

enum { kFinished = 1, kStopped = 2, kTimedOut = 3 };
static const double kNever = 1000.0 * 365 * 86400;
static void* volatile g_timer;
static volatile int g_ready, g_fired, g_released, g_info_seen;
static int g_info = 41;

static void stop_loop(void* timer, void* info)
{
    (void)timer;
    (void)info;
    CFRunLoopStop(CFRunLoopGetCurrent());
}
static void count(void* timer, void* info)
{
    (void)timer;
    g_fired++;
    if (info) g_info_seen = *(int*)info;
}
static void let_go(const void* info)
{
    (void)info;
    g_released++;
}

static void* queue(void* arg)
{
    (void)arg;
    void* const loop = CFRunLoopGetCurrent();
    check(loop != CFRunLoopGetMain(), "a thread has a run loop of its own");
    double t = CFAbsoluteTimeGetCurrent();
    check(CFRunLoopRunInMode(kCFRunLoopDefaultMode, 5.0, 0) == kFinished && CFAbsoluteTimeGetCurrent() - t < 1.0,
          "an empty loop ends at once");

    const double first = CFAbsoluteTimeGetCurrent() + kNever;
    void* const timer = CFRunLoopTimerCreate(kCFAllocatorDefault, first, first, 0, 0, stop_loop, 0);
    CFRunLoopAddTimer(loop, timer, kCFRunLoopCommonModes);
    CFRelease(timer);  // the loop keeps it
    check(CFRunLoopTimerIsValid(timer) && CFRunLoopContainsTimer(loop, timer, kCFRunLoopCommonModes), "the timer is in the loop");
    t = CFAbsoluteTimeGetCurrent();
    const int waited = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.2, 0);
    t = CFAbsoluteTimeGetCurrent() - t;
    check(waited == kTimedOut && t >= 0.19, "with nothing to do it waits its whole time");

    g_timer = timer;
    g_ready = 1;
    t = CFAbsoluteTimeGetCurrent();
    const int told = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 20.0, 0);
    t = CFAbsoluteTimeGetCurrent() - t;
    check(told == kStopped && t >= 0.1 && t < 10.0, "another thread sets the timer to now: the wait ends");
    check(CFRunLoopTimerGetNextFireDate(timer) > CFAbsoluteTimeGetCurrent() + 1.0e9, "and it is far away again");
    while (g_ready != 2) usleep(1000);
    check(CFRunLoopRunInMode(kCFRunLoopDefaultMode, 20.0, 0) == kStopped, "set before the wait began: not lost");
    CFRunLoopTimerSetNextFireDate(timer, CFAbsoluteTimeGetCurrent() + 0.05);
    CFRunLoopRun();  // comes back only when stopped
    check(1, "CFRunLoopRun stops too");
    CFRunLoopTimerInvalidate(timer);
    check(CFRunLoopRunInMode(kCFRunLoopDefaultMode, 5.0, 0) == kFinished, "without the timer the loop is empty again");

    struct context ctx = {0, &g_info, 0, let_go, 0};
    void* const once = CFRunLoopTimerCreate(0, CFAbsoluteTimeGetCurrent() + 0.03, 0.0, 0, 0, count, &ctx);
    CFRunLoopAddTimer(loop, once, kCFRunLoopDefaultMode);
    check(CFRunLoopRunInMode(kCFRunLoopDefaultMode, 5.0, 0) == kFinished && g_fired == 1 && g_info_seen == 41,
          "a timer that fires once, then leaves the loop");
    check(!CFRunLoopTimerIsValid(once) && !g_released, "it is invalid, its owner still has it");
    CFRelease(once);
    check(g_released == 1, "let go with its context");

    g_fired = 0;
    void* const often = CFRunLoopTimerCreate(0, CFAbsoluteTimeGetCurrent(), 0.02, 0, 0, count, 0);
    CFRunLoopAddTimer(loop, often, kCFRunLoopDefaultMode);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.3, 1);
    check(g_fired >= 4 && g_fired <= 17, "a repeating timer");
    CFRunLoopRemoveTimer(loop, often, kCFRunLoopDefaultMode);
    check(CFRunLoopTimerIsValid(often) && !CFRunLoopContainsTimer(loop, often, kCFRunLoopDefaultMode), "taken out it stays valid");
    CFRelease(often);
    return 0;
}

int main(void)
{
    pthread_t thread;
    pthread_create(&thread, 0, queue, 0);
    while (!g_ready) usleep(1000);
    usleep(150000);
    CFRunLoopTimerSetNextFireDate(g_timer, CFAbsoluteTimeGetCurrent());
    usleep(100000);
    CFRunLoopTimerSetNextFireDate(g_timer, CFAbsoluteTimeGetCurrent());
    g_ready = 2;
    pthread_join(thread, 0);
    exit(finish());
}
