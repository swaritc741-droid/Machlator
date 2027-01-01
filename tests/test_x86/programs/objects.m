// Objective-C of an Intel program: its own classes, results of every kind, its methods and blocks called by the
// runtime's frameworks, their variadic methods. (@throw is in no program's reach yet: the runtime has none.)
#include "bench.h"
#define nil ((id)0)
typedef signed char BOOL;
typedef long NSInteger;
typedef unsigned long NSUInteger;
typedef struct { NSUInteger location, length; } NSRange;
typedef struct { double x, y; } CGPoint;
typedef struct { double width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;
typedef struct { double a, b, c, d, tx, ty; } CGAffineTransform;
typedef struct { double x, y, z; } Three;
typedef struct { float x, y, z; } Three_f;
typedef struct { int number; double value; } Mixed;
typedef struct { unsigned long state; id __unsafe_unretained* itemsPtr; unsigned long* mutationsPtr; unsigned long extra[5]; } NSFastEnumerationState;
@class NSString, NSArray, NSDictionary, NSNotification;
__attribute__((objc_root_class)) @interface NSObject { Class isa; }
+ (id)alloc; + (id)new; + (Class)class; - (id)init; - (id)retain; - (void)release; - (id)autorelease; - (void)dealloc;
- (NSUInteger)hash; - (BOOL)isEqual:(id)o; - (NSString*)description; - (id)copy; - (Class)class; - (BOOL)isKindOfClass:(Class)c;
- (BOOL)respondsToSelector:(SEL)s; - (id)performSelector:(SEL)s withObject:(id)o; - (id)valueForKey:(NSString*)k;
- (void)setValue:(id)v forKey:(NSString*)k; + (void)initialize; + (void)load;
@end
@interface NSString : NSObject
+ (id)stringWithFormat:(NSString*)f, ...; - (id)initWithFormat:(NSString*)f, ...; + (id)stringWithUTF8String:(const char*)s;
- (const char*)UTF8String; - (NSUInteger)length; - (BOOL)isEqualToString:(NSString*)s; - (NSRange)rangeOfString:(NSString*)s;
- (NSString*)substringWithRange:(NSRange)r; - (NSArray*)componentsSeparatedByString:(NSString*)s; - (double)doubleValue; - (float)floatValue;
- (NSInteger)integerValue; - (NSInteger)compare:(NSString*)s; - (NSString*)stringByAppendingFormat:(NSString*)f, ...;
@end
@interface NSMutableString : NSString
+ (id)string; - (void)appendFormat:(NSString*)f, ...; - (void)appendString:(NSString*)s;
@end
@interface NSConstantString : NSString { const char* text; unsigned int len; }
@end
extern Class __CFConstantStringClassReference[];
@interface NSArray : NSObject
+ (id)arrayWithObjects:(id)a, ...; - (NSUInteger)count; - (id)objectAtIndex:(NSUInteger)i;
- (NSArray*)sortedArrayUsingFunction:(NSInteger (*)(id, id, void*))f context:(void*)c; - (NSArray*)sortedArrayUsingSelector:(SEL)s;
- (NSArray*)sortedArrayUsingComparator:(NSInteger (^)(id, id))b; - (void)enumerateObjectsUsingBlock:(void (^)(id, NSUInteger, BOOL*))b;
- (NSString*)componentsJoinedByString:(NSString*)s; - (unsigned long)countByEnumeratingWithState:(NSFastEnumerationState*)s objects:(id __unsafe_unretained*)o count:(unsigned long)n;
- (void)makeObjectsPerformSelector:(SEL)s withObject:(id)o; - (NSUInteger)indexOfObject:(id)o;
@end
@interface NSMutableArray : NSArray
+ (id)array; - (void)addObject:(id)o; - (void)removeObjectAtIndex:(NSUInteger)i;
@end
@interface NSDictionary : NSObject
+ (id)dictionaryWithObjectsAndKeys:(id)a, ...; - (id)initWithObjectsAndKeys:(id)a, ...; - (id)objectForKey:(id)k; - (NSUInteger)count;
- (void)enumerateKeysAndObjectsUsingBlock:(void (^)(id, id, BOOL*))b;
@end
@interface NSMutableDictionary : NSDictionary
+ (id)dictionary; - (void)setObject:(id)o forKey:(id)k;
@end
@interface NSSet : NSObject
+ (id)setWithObjects:(id)a, ...; - (NSUInteger)count; - (BOOL)containsObject:(id)o;
@end
@interface NSNumber : NSObject
+ (id)numberWithInt:(int)i; + (id)numberWithDouble:(double)d; + (id)numberWithFloat:(float)f; + (id)numberWithBool:(BOOL)b;
- (int)intValue; - (double)doubleValue; - (float)floatValue; - (BOOL)boolValue; - (NSInteger)compare:(id)o;
@end
@interface NSValue : NSObject
+ (id)valueWithRect:(CGRect)r; - (CGRect)rectValue; + (id)valueWithRange:(NSRange)r; - (NSRange)rangeValue; + (id)valueWithPoint:(CGPoint)p; - (CGPoint)pointValue;
@end
@interface NSAutoreleasePool : NSObject
- (void)drain;
@end
@interface NSNotificationCenter : NSObject
+ (id)defaultCenter; - (void)addObserver:(id)o selector:(SEL)s name:(NSString*)n object:(id)x; - (void)postNotificationName:(NSString*)n object:(id)x;
- (void)removeObserver:(id)o; - (id)addObserverForName:(NSString*)n object:(id)x queue:(id)q usingBlock:(void (^)(NSNotification*))b;
@end
@interface NSNotification : NSObject
- (NSString*)name; - (id)object;
@end
@interface NSException : NSObject
+ (id)exceptionWithName:(NSString*)n reason:(NSString*)r userInfo:(id)u; - (NSString*)name; - (NSString*)reason; - (void)raise;
+ (void)raise:(NSString*)n format:(NSString*)f, ...;
@end
@interface NSThread : NSObject
+ (void)detachNewThreadSelector:(SEL)s toTarget:(id)t withObject:(id)o;
@end
extern void NSLog(NSString*, ...);
extern BOOL CGRectContainsPoint(CGRect, CGPoint);
extern CGAffineTransform CGAffineTransformMakeScale(double, double);
extern id objc_msgSend(id, SEL, ...);
extern BOOL class_addMethod(Class, SEL, void*, const char*);
extern void* class_getMethodImplementation(Class, SEL);
extern void* class_getInstanceMethod(Class, SEL);
extern void method_exchangeImplementations(void*, void*);
extern void* method_setImplementation(void*, void*);
extern SEL sel_registerName(const char*);
extern Class objc_allocateClassPair(Class, const char*, size_t);
extern void objc_registerClassPair(Class);
extern void objc_setAssociatedObject(id, const void*, id, uintptr_t);
extern id objc_getAssociatedObject(id, const void*);
extern void* imp_implementationWithBlock(id);
extern int usleep(unsigned);
typedef struct { long version; const void* (*retain)(void*, const void*); void (*release)(void*, const void*); void* describe; BOOL (*equal)(const void*, const void*); } CFArrayCallBacks;
extern void* CFArrayCreateMutable(void*, long, const CFArrayCallBacks*);
extern void CFArrayAppendValue(void*, const void*);
extern const void* CFArrayGetValueAtIndex(void*, long);
typedef struct { long location, length; } CFRange;
extern void CFArraySortValues(void*, CFRange, long (*)(const void*, const void*, void*), void*);
extern void CFArrayApplyFunction(void*, CFRange, void (*)(const void*, void*), void*);
extern void CFRelease(void*);
extern void* CFRunLoopGetCurrent(void);
extern int CFRunLoopRunInMode(const void*, double, unsigned char);
extern void* const kCFRunLoopDefaultMode;
extern double CFAbsoluteTimeGetCurrent(void);
extern const double kCFAbsoluteTimeIntervalSince1970;
extern void* CFRunLoopTimerCreate(void*, double, double, unsigned long, long, void (*)(void*, void*), void*);
extern void CFRunLoopAddTimer(void*, void*, const void*);
extern void CFRunLoopRemoveTimer(void*, void*, const void*);
extern void CFRunLoopTimerSetNextFireDate(void*, double);
extern double CFRunLoopTimerGetNextFireDate(void*);
extern void CFRunLoopTimerInvalidate(void*);
extern void* CFURLCreateAbsoluteURLWithBytes(void*, const unsigned char*, long, unsigned, void*, unsigned char);
extern long CFURLGetBytes(void*, unsigned char*, long);
extern void* dispatch_get_global_queue(long, unsigned long);
extern void* dispatch_queue_create(const char*, void*);
extern void dispatch_async(void*, void (^)(void));
extern void dispatch_sync(void*, void (^)(void));
extern void dispatch_apply(size_t, void*, void (^)(size_t));
extern void dispatch_async_f(void*, void*, void (*)(void*));
extern void* dispatch_semaphore_create(long);
extern long dispatch_semaphore_wait(void*, uint64_t);
extern long dispatch_semaphore_signal(void*);
extern void dispatch_once(long*, void (^)(void));

static int g_loaded, g_initialized;
static int g_fired;
static void timer_fired(void* timer, void* info) {
    if (timer && !info) g_fired++;
}
static volatile int g_threads;

@interface Animal : NSObject {
@public
    int age_;
    double speed_;
    float weight_;
    BOOL wild_;
    NSString* name_;
}
@property(nonatomic) int age;
@property(nonatomic) double speed;
@property(nonatomic) float weight;
@property(nonatomic) BOOL wild;
@property(nonatomic, retain) NSString* name;
@end
@implementation Animal
@synthesize age = age_, speed = speed_, weight = weight_, wild = wild_, name = name_;
+ (void)load { g_loaded++; }
+ (void)initialize { if (self == [Animal class]) g_initialized++; }
- (void)dealloc { [name_ release]; [super dealloc]; }
- (CGRect)frame { return (CGRect){{1, 2}, {age_, speed_}}; }
- (CGRect)frameMovedBy:(double)by inside:(CGRect)r scale:(float)s { return (CGRect){{r.origin.x + by, r.origin.y + by}, {r.size.width * s, r.size.height * s}}; }
- (CGPoint)point { return (CGPoint){age_, weight_}; }
- (Three)three { return (Three){1, 2, speed_}; }
- (Three_f)threeFloats { return (Three_f){1.5f, 2.5f, weight_}; }
- (Mixed)mixed { return (Mixed){age_, speed_}; }
- (NSRange)range { return (NSRange){3, 4}; }
- (long double)precise { return (long double)speed_ * 2; }
- (float)half:(float)f { return f / 2; }
- (long)many:(int)a b:(double)b c:(long)c d:(float)d e:(char)e f:(short)f g:(unsigned char)g h:(long)h i:(double)i { return a + (long)b * 10 + c * 100 + (long)d * 1000 + e * 10000 + f * 100000 + g * 1000000L + h * 10000000L + (long)i * 100000000L; }
- (int)sum:(int)n, ... { __builtin_va_list ap; __builtin_va_start(ap, n); int s = 0; while (n--) s += __builtin_va_arg(ap, int); __builtin_va_end(ap); return s; }
- (NSString*)description { return [NSString stringWithFormat:@"<%s of %d>", "animal", age_]; }
- (NSUInteger)hash { return (NSUInteger)age_; }
- (BOOL)isEqual:(id)o { return [o isKindOfClass:[Animal class]] && ((Animal*)o)->age_ == age_; }
- (id)copyWithZone:(void*)z { Animal* a = [Animal new]; a->age_ = age_; return a; }
- (NSInteger)compare:(Animal*)o { return age_ < o->age_ ? -1 : age_ > o->age_; }
- (void)told:(NSNotification*)n { age_ += [[n name] isEqualToString:@"Older"] ? 1 : 1000; }
- (void)grow:(NSNumber*)by { age_ += [by intValue]; }
- (void)work:(id)arg { __sync_fetch_and_add(&g_threads, [arg intValue]); }
@end
@interface Dog : Animal { long bones_[4]; }
@end
@implementation Dog
- (id)init { if ((self = [super init])) { bones_[3] = 77; age_ = 3; } return self; }
- (CGRect)frame { CGRect r = [super frame]; r.origin.x += 100; return r; }
- (Three)three { Three t = [super three]; t.x += 10; return t; }
- (long double)precise { return [super precise] + 1; }
- (long)bones { return bones_[3]; }
@end
@interface Animal (More)
- (int)twice;
@end
@implementation Animal (More)
- (int)twice { return age_ * 2; }
@end

/* the first message to a class runs its +initialize, with the message's own arguments on their way */
static double g_spent;
__attribute__((noinline)) static double spend(long a, long b, long c, long d, long e, long f, double x, double y, double z, double w)
{
    g_spent += a * x + b * y + c * z + d * w + e + f;
    return g_spent;
}
@interface Late : NSObject
@end
@implementation Late
+ (void)initialize { spend(11, 22, 33, 44, 55, 66, 7.5, 8.5, 9.5, 10.5); }
+ (long)a:(long)a b:(long)b c:(long)c d:(long)d x:(double)x y:(double)y z:(double)z w:(double)w
{
    return a + b * 10 + c * 100 + d * 1000 + (long)(x * 1e4 + y * 1e5 + z * 1e6 + w * 1e7) + (self == [Late class] ? 0 : 5);
}
@end
@interface Later : NSObject
@end
@implementation Later
+ (void)initialize { spend(12, 23, 34, 45, 56, 67, 1.5, 2.5, 3.5, 4.5); }
+ (CGRect)x:(double)x y:(double)y n:(long)n m:(long)m { return (CGRect){{x, y}, {n, m}}; }
@end

static double added(id self, SEL op, double x, int n) { return x * n + ((Animal*)self)->age_; }
static int replaced(id self, SEL op) { return -((Animal*)self)->age_; }
static long compare_longs(const void* a, const void* b, void* ctx) { return (long)a - (long)b; }
static void add_long(const void* v, void* ctx) { *(long*)ctx = *(long*)ctx * 10 + (long)v; }
static void plain_job(void* ctx) { *(int*)ctx = 321; }
static BOOL same(NSString* a, const char* b) { if (a && !strcmp([a UTF8String], b)) return 1; printf("     got %s\n", a ? [a UTF8String] : "nil"); return 0; }

int main(int argc, char** argv)
{
    NSAutoreleasePool* pool = [NSAutoreleasePool new];
    check(g_loaded == 1, "+load");
    Animal* a = [Animal new];
    Dog* d = [Dog new];
    check(g_initialized == 1, "+initialize");
    check([Late a:1 b:2 c:3 d:4 x:5 y:6 z:7 w:8] == 87654321, "+initialize leaves the message's arguments as they are");
    CGRect first = [Later x:1.25 y:2.5 n:3 m:4];
    check(first.origin.x == 1.25 && first.origin.y == 2.5 && first.size.width == 3 && first.size.height == 4 && g_spent != 0, "and a structure's place");
    a.age = 5; a.speed = 12.5; a.weight = 3.5f; a.wild = 1; a.name = @"Name";
    check(a.age == 5 && a.speed == 12.5 && a.weight == 3.5f && a.wild == 1 && same(a.name, "Name"), "properties");
    check([d bones] == 77 && d->age_ == 3 && [d twice] == 6, "ivars of a subclass, a category");
    d->speed_ = 2.25;
    CGRect r = [a frame], q = [d frame];
    check(r.origin.x == 1 && r.origin.y == 2 && r.size.width == 5 && r.size.height == 12.5, "a structure through memory");
    check(q.origin.x == 101 && q.size.width == 3 && q.size.height == 2.25, "and from super");
    q = [a frameMovedBy:10 inside:r scale:2];
    check(q.origin.x == 11 && q.origin.y == 12 && q.size.width == 10 && q.size.height == 25, "a structure in, a structure out");
    CGPoint p = [a point];
    check(p.x == 5 && p.y == 3.5, "two doubles");
    Three t = [d three];
    check(t.x == 11 && t.y == 2 && t.z == 2.25, "three doubles, with super");
    Three_f tf = [a threeFloats];
    check(tf.x == 1.5f && tf.y == 2.5f && tf.z == 3.5f, "three floats");
    Mixed m = [a mixed];
    check(m.number == 5 && m.value == 12.5, "an int and a double");
    NSRange g = [a range];
    check(g.location == 3 && g.length == 4, "two longs");
    check([d precise] == 5.5L, "a long double, with super");
    check([a half:7] == 3.5f, "a float");
    check([a many:1 b:2 c:3 d:4 e:5 f:6 g:7 h:8 i:9] == 987654321, "nine arguments");
    check([a sum:9, 1, 2, 3, 4, 5, 6, 7, 8, 9] == 45, "a variadic method of its own");
    Animal* none = nil;
    r = [none frame]; p = [none point]; t = [none three];
    check([none age] == 0 && [none speed] == 0 && r.size.width == 0 && p.x == 0 && t.z == 0 && ![none name], "messages to nil");

    NSString* s = [NSString stringWithFormat:@"%d %ld %.3f %s %@ %c %x %lld %g %@ %5.1f|%-4d|%u", 1, 2L, 3.25, "four", @"five", '6', 0xabc, 1LL << 40, 0.5, a, 9.75, 7, 4000000000u];
    check(same(s, "1 2 3.250 four five 6 abc 1099511627776 0.5 <animal of 5>   9.8|7   |4000000000"), "stringWithFormat:");
    // Flags behind the width, as PLCrashReporter's text of a crash writes them.
    s = [NSString stringWithFormat:@"%18#llx - %18#llx %@%@ %@  <%@> %@", 0x100000000LL, 0x10abcdefLL, @"+", @"game", @"x86_64", @"id", @"/a"];
    check(same(s, "       0x100000000 -         0x10abcdef +game x86_64  <id> /a"), "flags behind the width");
    s = [NSString stringWithFormat:@"%2$@ of %1$d, %4$.1f %3$s|%2$@", 7, @"two", "three", 4.25];
    check(same(s, "two of 7, 4.2 three|two"), "arguments by number");
    s = [NSString stringWithFormat:@"%*d|%-*d|%.*f|%.*s|%y %@", 5, 42, 4, 7, 2, 1.0, 3, "abcdef", @"end"];
    check(same(s, "   42|7   |1.00|abc|%y end"), "widths and precisions from arguments");
    s = [[[NSString alloc] initWithFormat:@"%.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %.1f %d", 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0, 11] autorelease];
    check(same(s, "1.0 2.0 3.0 4.0 5.0 6.0 7.0 8.0 9.0 10.0 11"), "ten doubles");
    NSMutableString* ms = [NSMutableString string];
    [ms appendString:@"a"]; [ms appendFormat:@"%d%@", 5, @"b"];
    check(same([ms stringByAppendingFormat:@"-%.2f", 1.5], "a5b-1.50"), "appendFormat:");
    g = [s rangeOfString:@"4.0"];
    check(g.location == 12 && g.length == 3 && same([s substringWithRange:g], "4.0"), "ranges");
    check([@"2.5" doubleValue] == 2.5 && [@"2.5" floatValue] == 2.5f && [@"-12" integerValue] == -12, "numbers of strings");

    NSArray* words = [NSArray arrayWithObjects:@"ccc", @"a", @"dddd", @"bb", @"eeeee", @"ffffff", @"ggggggg", @"hhhhhhhh", nil];
    check([words count] == 8 && same([words objectAtIndex:7], "hhhhhhhh"), "arrayWithObjects:");
    check(same([[words sortedArrayUsingComparator:^NSInteger(id x, id y) { return [y compare:x]; }] objectAtIndex:0], "hhhhhhhh"), "sorted by a block");
    NSMutableArray* zoo = [NSMutableArray array];
    for (int i = 0; i < 10; i++) { Animal* x = [[Animal new] autorelease]; x.age = (i * 7) % 10; [zoo addObject:x]; }
    NSArray* sorted = [zoo sortedArrayUsingSelector:@selector(compare:)];
    int right = 1, sum = 0;
    for (int i = 0; i < 10; i++) right &= [[sorted objectAtIndex:i] age] == i;
    for (Animal* x in sorted) sum = sum * 3 + x.age;
    check(right && sum == 14757, "sorted by a selector, for ... in");
    check([zoo indexOfObject:[sorted objectAtIndex:4]] == 2, "isEqual: of its own class");
    [zoo makeObjectsPerformSelector:@selector(grow:) withObject:[NSNumber numberWithInt:5]];
    check([[zoo objectAtIndex:1] age] == 12, "makeObjectsPerformSelector:");
    __block int seen = 0;
    [words enumerateObjectsUsingBlock:^(id o, NSUInteger i, BOOL* stop) { seen += (int)[o length] * 10 + (int)i; if (i == 3) *stop = 1; }];
    check(seen == 106, "enumerateObjectsUsingBlock:");
    NSDictionary* dict = [NSDictionary dictionaryWithObjectsAndKeys:@"one", @"1", @"two", @"2", @"three", @"3", nil];
    check([dict count] == 3 && same([dict objectForKey:@"2"], "two"), "dictionaryWithObjectsAndKeys:");
    dict = [[[NSDictionary alloc] initWithObjectsAndKeys:@"x", @"k", nil] autorelease];
    check([dict count] == 1 && same([dict objectForKey:@"k"], "x"), "initWithObjectsAndKeys:");
    check([[NSSet setWithObjects:@"1", @"2", @"2", nil] count] == 2, "setWithObjects:");
    check([[NSNumber numberWithDouble:2.75] doubleValue] == 2.75 && [[NSNumber numberWithFloat:1.25f] floatValue] == 1.25f && [[NSNumber numberWithBool:1] boolValue] == 1, "NSNumber");
    r = [[NSValue valueWithRect:(CGRect){{1, 2}, {3, 4}}] rectValue];
    g = [[NSValue valueWithRange:(NSRange){5, 6}] rangeValue];
    p = [[NSValue valueWithPoint:(CGPoint){7, 8}] pointValue];
    check(r.origin.x == 1 && r.size.height == 4 && g.location == 5 && g.length == 6 && p.x == 7 && p.y == 8, "NSValue");
    check(CGRectContainsPoint((CGRect){{5, 6}, {5, 4}}, (CGPoint){6, 7}) && !CGRectContainsPoint((CGRect){{5, 6}, {5, 4}}, (CGPoint){1, 7}), "CGRect");
    CGAffineTransform tr = CGAffineTransformMakeScale(2, 3);
    check(tr.a == 2 && tr.b == 0 && tr.d == 3 && tr.tx == 0, "CGAffineTransform");
    NSNotificationCenter* c = [NSNotificationCenter defaultCenter];
    [c addObserver:a selector:@selector(told:) name:@"Older" object:nil];
    [c postNotificationName:@"Older" object:nil];
    [c postNotificationName:@"Other" object:nil];
    check(a.age == 6, "a notification");
    [c removeObserver:a];
    __block int heard = 0;
    [c addObserverForName:@"Block" object:nil queue:nil usingBlock:^(NSNotification* n) { heard += same([n name], "Block"); }];
    [c postNotificationName:@"Block" object:nil];
    check(heard == 1 && a.age == 6, "and a block's");
    [a performSelector:@selector(grow:) withObject:[NSNumber numberWithInt:4]];
    check(a.age == 10 && [a respondsToSelector:@selector(twice)] && ![a respondsToSelector:@selector(count)], "performSelector:");

    check(class_addMethod([Animal class], sel_registerName("added:times:"), (void*)added, "d@:di"), "class_addMethod");
    check(((double (*)(id, SEL, double, int))objc_msgSend)(d, sel_registerName("added:times:"), 1.5, 4) == 9, "a function as a method");
    int (*twice)(id, SEL) = (int (*)(id, SEL))class_getMethodImplementation([Animal class], @selector(twice));
    check(twice(a, @selector(twice)) == 20, "class_getMethodImplementation");
    NSUInteger (*length)(id, SEL) = (NSUInteger (*)(id, SEL))class_getMethodImplementation([@"abc" class], @selector(length));
    check(length(@"abcd", @selector(length)) == 4, "and of a class of the runtime");
    int (*before)(id, SEL) = (int (*)(id, SEL))method_setImplementation(class_getInstanceMethod([Animal class], @selector(twice)), (void*)replaced);
    check([a twice] == -10 && before(a, @selector(twice)) == 20, "method_setImplementation");
    Class made = objc_allocateClassPair([Dog class], "Puppy", 0);
    class_addMethod(made, @selector(twice), (void*)replaced, "i@:");
    objc_registerClassPair(made);
    Dog* puppy = [made new];
    check([puppy twice] == -3 && [puppy bones] == 77, "a class made at run time");
    [puppy release];
    static int key;
    objc_setAssociatedObject(a, &key, @"tied", 1);
    check(same(objc_getAssociatedObject(a, &key), "tied"), "associated objects");

    void* cf = CFArrayCreateMutable(NULL, 0, NULL);
    for (long i = 0; i < 6; i++) CFArrayAppendValue(cf, (void*)((i * 5) % 6 + 1));
    CFArraySortValues(cf, (CFRange){0, 6}, compare_longs, NULL);
    long digits = 0;
    CFArrayApplyFunction(cf, (CFRange){0, 6}, add_long, &digits);
    check(digits == 123456, "CFArray sorts and walks with functions of the program");
    CFRelease(cf);

    // WebKit's shared timer: first time and interval far away, set to its next time whenever something is due.
    const double never = 63113904000.0;
    void* loop = CFRunLoopGetCurrent();
    void* timer = CFRunLoopTimerCreate(NULL, never, never, 0, 0, timer_fired, NULL);
    CFRunLoopAddTimer(loop, timer, kCFRunLoopDefaultMode);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, 0);
    const int not_yet = g_fired;
    CFRunLoopTimerSetNextFireDate(timer, CFAbsoluteTimeGetCurrent() + 0.02);
    for (int i = 0; i < 40 && g_fired == not_yet; i++) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, 0);
    const int once_set = g_fired;
    CFRunLoopTimerSetNextFireDate(timer, CFAbsoluteTimeGetCurrent());
    for (int i = 0; i < 40 && g_fired == once_set; i++) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, 0);
    const int twice_set = g_fired;
    CFRunLoopTimerSetNextFireDate(timer, CFAbsoluteTimeGetCurrent() + 0.05);
    CFRunLoopRemoveTimer(loop, timer, kCFRunLoopDefaultMode);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.15, 0);
    check(not_yet == 0 && once_set == 1 && twice_set == 2 && g_fired == 2, "a run loop's timer set to its next time");
    check(CFRunLoopTimerGetNextFireDate(timer) < never && kCFAbsoluteTimeIntervalSince1970 == 978307200.0, "the time it is set to");
    CFRunLoopTimerInvalidate(timer);
    CFRelease(timer);

    unsigned char text[64];
    void* url = CFURLCreateAbsoluteURLWithBytes(NULL, (const unsigned char*)"coui://ui/a.html", 16, 0x08000100, NULL, 1);
    check(url && CFURLGetBytes(url, NULL, 0) == 16 && CFURLGetBytes(url, text, 4) == -1 && CFURLGetBytes(url, text, 64) == 16 &&
              text[0] == 'c' && text[15] == 'l', "the bytes of a URL");
    if (url) CFRelease(url);

    static long once;
    __block int ran = 0;
    for (int i = 0; i < 3; i++) dispatch_once(&once, ^{ ran++; });
    void* queue = dispatch_queue_create("own", NULL);
    void* sem = dispatch_semaphore_create(0);
    for (int i = 0; i < 100; i++) dispatch_async(queue, ^{ ran += i; });
    dispatch_sync(queue, ^{ ran += 10000; });
    check(ran == 14951, "blocks on a queue");
    __block volatile int applied = 0;
    dispatch_apply(1000, dispatch_get_global_queue(0, 0), ^(size_t i) { __sync_fetch_and_add(&applied, (int)i); });
    check(applied == 499500, "dispatch_apply");
    int plain = 0;
    dispatch_async_f(queue, &plain, plain_job);
    dispatch_async(queue, ^{ dispatch_semaphore_signal(sem); });
    dispatch_semaphore_wait(sem, ~0ull);
    check(plain == 321, "dispatch_async_f, a semaphore");
    for (int i = 0; i < 4; i++) [NSThread detachNewThreadSelector:@selector(work:) toTarget:a withObject:[NSNumber numberWithInt:i + 1]];
    for (int i = 0; i < 3000 && g_threads != 10; i++) usleep(1000);
    check(g_threads == 10, "threads that begin in a method");
    @synchronized(a) { @synchronized(a) { ran = 1; } }
    check(ran == 1, "@synchronized");

    NSLog(@"a line of the log: %d %.2f %@", 12, 3.5, @"end");
    [a release]; [d release];
    [pool drain];
    exit(finish());
}
