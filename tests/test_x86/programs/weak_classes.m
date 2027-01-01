// Classes a program names weakly, as "there if this macOS has them": Unity's video player (issue 276) and LWJGL's window
// (issue 275) name AppKit's and AVFoundation's that way. And what LWJGL asks of them next: a call through NSInvocation, a
// view as large as the screen, a library opened by the calls of before 10.4.
#include "bench.h"
#define nil ((id)0)
typedef signed char BOOL;
typedef long NSInteger;
typedef unsigned long NSUInteger;
typedef struct { double x, y; } CGPoint;
typedef struct { double width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;
@class NSString, NSMethodSignature;
__attribute__((objc_root_class)) @interface NSObject { Class isa; }
+ (id)alloc; + (id)new; + (Class)class; - (id)init; - (void)release; + (NSMethodSignature*)instanceMethodSignatureForSelector:(SEL)s;
- (Class)class;
@end
@interface NSString : NSObject
+ (id)stringWithUTF8String:(const char*)s; - (BOOL)isCaseInsensitiveLike:(NSString*)s; - (const char*)UTF8String;
- (NSString*)substringFromIndex:(NSUInteger)i;
@end
@interface NSMethodSignature : NSObject
+ (id)signatureWithObjCTypes:(const char*)t; - (NSUInteger)numberOfArguments; - (const char*)getArgumentTypeAtIndex:(NSUInteger)i;
- (const char*)methodReturnType; - (NSUInteger)methodReturnLength;
@end
@interface NSInvocation : NSObject
+ (id)invocationWithMethodSignature:(NSMethodSignature*)s; - (void)setSelector:(SEL)s; - (void)setTarget:(id)t;
- (void)setArgument:(void*)p atIndex:(NSInteger)i; - (void)getArgument:(void*)p atIndex:(NSInteger)i; - (void)invoke;
- (void)getReturnValue:(void*)p; - (void)retainArguments; - (void)invokeWithTarget:(id)t;
@end
@interface NSAutoreleasePool : NSObject
- (void)drain;
@end
@interface NSView : NSObject
- (id)initWithFrame:(CGRect)r; - (id)window; - (BOOL)enterFullScreenMode:(id)s withOptions:(id)o; - (BOOL)isInFullScreenMode;
- (void)exitFullScreenModeWithOptions:(id)o;
@end
@interface NSWindow : NSObject
- (id)firstResponder; - (CGRect)frame; - (double)backingScaleFactor;
@end
Class objc_getClass(const char*);
Class objc_getMetaClass(const char*);
Class object_getClass(id);

#define WEAK(variable, symbol) extern char variable[] __asm__(symbol) __attribute__((weak_import))
WEAK(player, "_OBJC_CLASS_$_AVPlayer");
WEAK(player_meta, "_OBJC_METACLASS_$_AVPlayer");
WEAK(output, "_OBJC_CLASS_$_AVPlayerItemVideoOutput");
WEAK(format, "_OBJC_CLASS_$_NSOpenGLPixelFormat");
WEAK(table, "_OBJC_CLASS_$_NSMapTable");
WEAK(text, "_OBJC_CLASS_$_NSString");
WEAK(nothing, "_OBJC_CLASS_$_NoSuchClassOnAnyMac");
WEAK(nothing_meta, "_OBJC_METACLASS_$_NoSuchClassOnAnyMac");

@interface Counter : NSObject { int kept; }
- (double)add:(double)a to:(int)b and:(float)c; - (CGRect)rect:(CGRect)r by:(short)n; - (CGPoint)point; - (void)keep:(int)n; - (int)kept;
@end
@implementation Counter
- (double)add:(double)a to:(int)b and:(float)c { return a + b + c; }
- (CGRect)rect:(CGRect)r by:(short)n { r.origin.x += n; r.size.height *= n; return r; }
- (CGPoint)point { return (CGPoint){3.5, -2}; }
- (void)keep:(int)n { kept = n; }
- (int)kept { return kept; }
@end

static NSString* str(const char* s) { return [NSString stringWithUTF8String:s]; }
static NSInvocation* call(id target, SEL sel, const char* types)
{
    NSInvocation* v = [NSInvocation invocationWithMethodSignature:[NSMethodSignature signatureWithObjCTypes:types]];
    [v setSelector:sel];
    [v setTarget:target];
    return v;
}

void* NSAddImage(const char*, uint32_t);
void* NSLookupSymbolInImage(void*, const char*, uint32_t);
void* NSAddressOfSymbol(void*);

int main(void)
{
    NSAutoreleasePool* pool = [NSAutoreleasePool new];
    check(player != NULL && (Class)player == objc_getClass("AVPlayer"), "a class named weakly is there");
    check(player_meta != NULL && (Class)player_meta == objc_getMetaClass("AVPlayer"), "and its metaclass");
    check(player_meta == (char*)object_getClass((id)player), "which is the class's own");
    check(output != NULL && format != NULL && table != NULL, "more of them");
    check(text != NULL && (Class)text == objc_getClass("NSString"), "a class that was always there");
    check(nothing == NULL && nothing_meta == NULL, "a class no Mac has stays away");
    check([Counter class] == objc_getClass("Counter"), "the program's own class");
    id const made = [[(Class)table alloc] init];
    check(made != nil && [made class] == (Class)table, "one can be made");
    [made release];

    NSMethodSignature* sig = [NSMethodSignature signatureWithObjCTypes:"d32@0:8d16i24f28"];
    check([sig numberOfArguments] == 5 && !strcmp([sig methodReturnType], "d") && [sig methodReturnLength] == 8, "a signature");
    check(!strcmp([sig getArgumentTypeAtIndex:0], "@") && !strcmp([sig getArgumentTypeAtIndex:3], "i"), "its arguments");

    Counter* c = [Counter new];
    double a = 1.25, sum = 0;
    int b = -7, n = 42, kept = 0;
    float f = 0.5f;
    short by = -3;
    NSInvocation* v = call(c, @selector(add:to:and:), "d32@0:8d16i24f28");
    [v setArgument:&a atIndex:2];
    [v setArgument:&b atIndex:3];
    [v setArgument:&f atIndex:4];
    [v invoke];
    [v getReturnValue:&sum];
    check(sum == 1.25 - 7 + 0.5, "a call with a double, an int and a float");
    b = 0;
    [v getArgument:&b atIndex:3];
    check(b == -7, "what an argument was set to");
    v = call(c, @selector(keep:), "v20@0:8i16");
    [v setArgument:&n atIndex:2];
    [v retainArguments];
    [v invoke];
    v = call(nil, @selector(kept), "i16@0:8");
    [v invokeWithTarget:c];
    [v getReturnValue:&kept];
    check(kept == 42, "a call without an answer and one with a whole number");
    CGPoint p = {0, 0};
    v = call(c, @selector(point), "{CGPoint=dd}16@0:8");
    [v invoke];
    [v getReturnValue:&p];
    check(p.x == 3.5 && p.y == -2, "a point");
    CGRect r = {{1, 2}, {3, 4}}, moved = {{0, 0}, {0, 0}};
    v = call(c, @selector(rect:by:), "{CGRect={CGPoint=dd}{CGSize=dd}}52@0:8{CGRect={CGPoint=dd}{CGSize=dd}}16s48");
    [v setArgument:&r atIndex:2];
    [v setArgument:&by atIndex:3];
    [v invoke];
    [v getReturnValue:&moved];
#if defined(__aarch64__)
    check(moved.origin.x == -2 && moved.origin.y == 2 && moved.size.width == 3 && moved.size.height == -12, "a rectangle");
#endif
    id part = nil;
    NSUInteger from = 2;
    v = call(str("window"), @selector(substringFromIndex:), "@24@0:8Q16");
    [v setArgument:&from atIndex:2];
    [v invoke];
    [v getReturnValue:&part];
    check(part != nil && !strcmp([part UTF8String], "ndow"), "an object from a method of the framework");

    NSView* view = [[NSView alloc] initWithFrame:(CGRect){{0, 0}, {640, 480}}];
    check([view window] == nil && ![view isInFullScreenMode], "a view of its own");
    check([view enterFullScreenMode:nil withOptions:nil] && [view isInFullScreenMode], "takes the whole screen");
    NSWindow* w = [view window];
    check(w != nil && [w firstResponder] == view && [w frame].size.width >= 640, "in a window that gives it the keys");
    double scale = -1;
    v = [NSInvocation invocationWithMethodSignature:[[w class] instanceMethodSignatureForSelector:@selector(backingScaleFactor)]];
    [v setSelector:@selector(backingScaleFactor)];
    [v setTarget:w];
    [v invoke];
    [v getReturnValue:&scale];
    check(scale == [w backingScaleFactor] && scale >= 1, "the window's scale, asked as LWJGL asks");
    [view exitFullScreenModeWithOptions:nil];
    check(![view isInFullScreenMode], "and gives it back");

    check([str("macosx") isCaseInsensitiveLike:str("MacOSX")] && [str("Aqua dark") isCaseInsensitiveLike:str("aqua*")], "text like a pattern");
    check([str("abcabd") isCaseInsensitiveLike:str("*AB?")] && ![str("abc") isCaseInsensitiveLike:str("ab")] && ![str("abc") isCaseInsensitiveLike:str("*b")],
          "and unlike one");
    void* const library = NSAddImage("/usr/lib/libSystem.B.dylib", 4);
    void* const found = library ? NSLookupSymbolInImage(library, "_strlen", 4) : NULL;
    check(found && ((size_t (*)(const char*))NSAddressOfSymbol(found))("four") == 4, "a function of a library, by the old calls");
    check(library && !NSLookupSymbolInImage(library, "_no_such_function_here", 4), "one it does not have");
    [pool drain];
    return finish();
}
