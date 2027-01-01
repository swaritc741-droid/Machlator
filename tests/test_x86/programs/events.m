// Events a program posts to itself: the way the ports of Feral Interactive end a wait of their main thread (Rise of the Tomb
// Raider). With them a few methods these ports send: a modal session, a format with a va_list, ranges, an order by a function.
#include "bench.h"
#define nil ((id)0)
typedef signed char BOOL;
typedef long NSInteger;
typedef unsigned long NSUInteger;
typedef struct { NSUInteger location, length; } NSRange;
typedef struct { double x, y; } NSPoint;
typedef __builtin_va_list va_list;
@class NSString, NSArray, NSDate, NSEvent;
__attribute__((objc_root_class)) @interface NSObject { Class isa; }
+ (id)alloc; + (id)new; - (id)init; - (id)retain; - (void)release; - (id)autorelease;
@end
@interface NSString : NSObject
- (id)initWithFormat:(NSString*)f arguments:(va_list)a; + (id)stringWithUTF8String:(const char*)s; - (const char*)UTF8String;
- (NSRange)rangeOfCharacterFromSet:(id)s options:(NSUInteger)o range:(NSRange)r; - (id)dataUsingEncoding:(NSUInteger)e allowLossyConversion:(BOOL)l;
@end
@interface NSConstantString : NSString { const char* text; unsigned int len; }
@end
extern Class __CFConstantStringClassReference[];
@interface NSArray : NSObject
+ (id)arrayWithObjects:(id)a, ...; - (NSUInteger)count; - (id)objectAtIndex:(NSUInteger)i;
- (NSArray*)sortedArrayUsingFunction:(NSInteger (*)(id, id, void*))f context:(void*)c;
@end
@interface NSData : NSObject
- (NSUInteger)length;
@end
@interface NSCharacterSet : NSObject
+ (id)decimalDigitCharacterSet;
@end
@interface NSDate : NSObject
+ (id)date; + (id)distantFuture; + (id)distantPast; + (id)dateWithTimeIntervalSinceNow:(double)s;
@end
@interface NSTimeZone : NSObject
+ (id)localTimeZone; - (NSInteger)secondsFromGMT; - (NSInteger)secondsFromGMTForDate:(NSDate*)d;
@end
@interface NSURL : NSObject
+ (id)fileURLWithPath:(NSString*)p isDirectory:(BOOL)d; - (BOOL)hasDirectoryPath;
@end
@interface NSThread : NSObject
+ (void)detachNewThreadSelector:(SEL)s toTarget:(id)t withObject:(id)o;
@end
@interface NSAutoreleasePool : NSObject
- (void)drain;
@end
@interface NSEvent : NSObject
+ (NSEvent*)otherEventWithType:(NSUInteger)t location:(NSPoint)p modifierFlags:(NSUInteger)f timestamp:(double)s windowNumber:(NSInteger)w
                       context:(id)c subtype:(short)u data1:(NSInteger)a data2:(NSInteger)b;
- (NSUInteger)type; - (short)subtype; - (NSInteger)data1; - (NSInteger)data2;
@end
@interface NSApplication : NSObject
+ (NSApplication*)sharedApplication; - (void)postEvent:(NSEvent*)e atStart:(BOOL)s; - (void)updateWindows; - (void)sendEvent:(NSEvent*)e;
- (NSEvent*)nextEventMatchingMask:(NSUInteger)m untilDate:(NSDate*)d inMode:(NSString*)o dequeue:(BOOL)q;
- (void*)beginModalSessionForWindow:(id)w; - (NSInteger)runModalSession:(void*)s; - (void)endModalSession:(void*)s;
@end
extern NSString* const NSDefaultRunLoopMode;
int usleep(unsigned);
NSString* CFStringCreateWithFormatAndArguments(void*, void*, NSString*, va_list);

static NSEvent* own(short subtype, NSInteger a, NSInteger b)
{
    NSPoint p = {0, 0};
    return [NSEvent otherEventWithType:15 location:p modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:subtype data1:a data2:b];
}
static NSEvent* next(NSUInteger mask, NSDate* until, BOOL take)
{
    return [[NSApplication sharedApplication] nextEventMatchingMask:mask untilDate:until inMode:NSDefaultRunLoopMode dequeue:take];
}
static NSString* made(NSString* format, ...)
{
    va_list a;
    __builtin_va_start(a, format);
    NSString* s = [[[NSString alloc] initWithFormat:format arguments:a] autorelease];
    __builtin_va_end(a);
    __builtin_va_start(a, format);
    NSString* other = [CFStringCreateWithFormatAndArguments(NULL, NULL, format, a) autorelease];
    __builtin_va_end(a);
    return strcmp([s UTF8String], [other UTF8String]) == 0 ? s : nil;
}
static NSInteger by_last(id a, id b, void* sign)
{
    const char *x = [a UTF8String], *y = [b UTF8String];
    return (NSInteger)(x[strlen(x) - 1] - y[strlen(y) - 1]) * *(int*)sign;
}

@interface Poster : NSObject
@end
@implementation Poster
- (void)post:(id)unused
{
    NSAutoreleasePool* pool = [[NSAutoreleasePool alloc] init];
    usleep(60000);
    [[NSApplication sharedApplication] postEvent:own(0x3039, 7, -9) atStart:1];
    [pool drain];
}
@end

int main(void)
{
    NSAutoreleasePool* pool = [[NSAutoreleasePool alloc] init];
    NSApplication* app = [NSApplication sharedApplication];
    while (next(~0ul, [NSDate distantPast], 1)) {}
    check(next(~0ul, nil, 1) == nil, "an empty queue");
    [NSThread detachNewThreadSelector:@selector(post:) toTarget:[Poster new] withObject:nil];
    NSEvent* e = next(~0ul, [NSDate distantFuture], 1);
    check(e && [e type] == 15 && [e subtype] == 0x3039 && [e data1] == 7 && [e data2] == -9, "another thread ends a wait without a limit");
    [app sendEvent:e];
    [app updateWindows];
    [app postEvent:own(1, 1, 0) atStart:0];
    [app postEvent:own(2, 2, 0) atStart:1];
    check(next(1ul << 10, [NSDate distantPast], 1) == nil, "a mask that does not take them");
    check([next(1ul << 15, nil, 0) subtype] == 2 && [next(1ul << 15, nil, 1) subtype] == 2, "looked at, then taken");
    check([next(~0ul, nil, 1) subtype] == 1 && next(~0ul, [NSDate dateWithTimeIntervalSinceNow:0.01], 1) == nil, "the one from the end, then none");
    void* session = [app beginModalSessionForWindow:nil];
    check(session && [app runModalSession:session] == -1002, "a modal session goes on");
    [app endModalSession:session];

    check(strcmp([made(@"%d %@ %.2f %s %ld %g", 5, @"five", 5.25, "V", 5000000000L, 0.5) UTF8String], "5 five 5.25 V 5000000000 0.5") == 0,
          "a format with a va_list");
    id digits = [NSCharacterSet decimalDigitCharacterSet];
    NSRange all = {0, 8}, tail = {3, 5}, r;
    NSString* text = [NSString stringWithUTF8String:"a1b2c3d4"];
    r = [text rangeOfCharacterFromSet:digits options:0 range:tail];
    check(r.location == 3 && r.length == 1, "a character of a set in a range");
    r = [text rangeOfCharacterFromSet:digits options:4 range:all];
    check(r.location == 7, "from the end");
    check([[text dataUsingEncoding:4 allowLossyConversion:1] length] == 8, "the bytes of a string");
    int sign = -1;
    NSArray* sorted = [[NSArray arrayWithObjects:@"x1", @"y3", @"z2", nil] sortedArrayUsingFunction:by_last context:&sign];
    check([sorted count] == 3 && strcmp([[sorted objectAtIndex:0] UTF8String], "y3") == 0 && strcmp([[sorted objectAtIndex:2] UTF8String], "x1") == 0,
          "an array in a function's order");
    NSTimeZone* zone = [NSTimeZone localTimeZone];
    check([zone secondsFromGMTForDate:[NSDate date]] == [zone secondsFromGMT], "the time zone's distance on a day");
    check([[NSURL fileURLWithPath:@"/tmp/x/" isDirectory:1] hasDirectoryPath] == 1, "a URL of a folder");
    [pool drain];
    exit(finish());
}
