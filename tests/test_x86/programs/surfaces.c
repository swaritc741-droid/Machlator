// What Deus Ex: Mankind Divided asks of IOSurface and CoreText before its first frame: a surface with a key that was missing
// (its constant is read, so it must not be null), and the measures of a font there is none of here.
#include "bench.h"
typedef const void* CFTypeRef;
extern const CFTypeRef kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat, kIOSurfacePixelSizeCastingAllowed;
extern const CFTypeRef kCFBooleanFalse;
extern const char kCFTypeDictionaryKeyCallBacks[], kCFTypeDictionaryValueCallBacks[];
CFTypeRef CFNumberCreate(void*, long, const void*);
CFTypeRef CFDictionaryCreate(void*, const CFTypeRef*, const CFTypeRef*, long, const void*, const void*);
void CFRelease(CFTypeRef);
long CFGetRetainCount(CFTypeRef);
_Bool CFStringGetCString(CFTypeRef, char*, long, uint32_t);
void* IOSurfaceCreate(CFTypeRef);
size_t IOSurfaceGetWidth(void*);
size_t IOSurfaceGetBytesPerRow(void*);
void* IOSurfaceGetBaseAddress(void*);
typedef struct { double x, y, w, h; } CGRect;
CFTypeRef CTFontCreateUIFontForLanguage(uint32_t, double, CFTypeRef);
CGRect CTFontGetBoundingBox(CFTypeRef);
double CTFontGetSize(CFTypeRef);
double CTFontGetAscent(CFTypeRef);
double CTFontGetDescent(CFTypeRef);
double CTFontGetLeading(CFTypeRef);

int main(void)
{
    char text[64] = "";
    check(kIOSurfacePixelSizeCastingAllowed && CFStringGetCString(kIOSurfacePixelSizeCastingAllowed, text, sizeof text, 0x08000100) &&
              !strcmp(text, "IOSurfacePixelSizeCastingAllowed"), "the key's text");
    const int w = 640, h = 360, bytes = 4, format = 'BGRA';
    const CFTypeRef keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat, kIOSurfacePixelSizeCastingAllowed};
    const CFTypeRef values[] = {CFNumberCreate(0, 9, &w), CFNumberCreate(0, 9, &h), CFNumberCreate(0, 9, &bytes), CFNumberCreate(0, 9, &format), kCFBooleanFalse};
    const CFTypeRef d = CFDictionaryCreate(0, keys, values, 5, kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks);
    void* const s = IOSurfaceCreate(d);
    check(s && IOSurfaceGetWidth(s) == 640 && IOSurfaceGetBytesPerRow(s) >= 2560 && IOSurfaceGetBaseAddress(s), "a surface");
    if (s) {
        check(CFGetRetainCount(s) == 1, "held once");
        CFRelease(s);  // with nothing drawn into it
    }
    const CFTypeRef font = CTFontCreateUIFontForLanguage(2, 13.0, 0);
    const CGRect box = CTFontGetBoundingBox(font);
    check(box.x == 0 && box.y == 0 && box.w == 0 && box.h == 0, "a font's box, returned in memory");
    check(CTFontGetSize(font) == 0 && CTFontGetAscent(font) == 0 && CTFontGetDescent(font) == 0 && CTFontGetLeading(font) == 0, "its measures");
    exit(finish());
}
