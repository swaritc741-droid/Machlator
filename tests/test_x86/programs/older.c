// The functions of CoreFoundation that programs of older Macs call (core_foundation_more.inl), from an Intel program: with
// structures handed over and given back in registers and in memory.
#include "bench.h"
typedef const void* CFTypeRef;
typedef struct { long location, length; } CFRange;
typedef struct { int32_t year; signed char month, day, hour, minute; double second; } CFGregorianDate;
char* getenv(const char*);
CFTypeRef CFStringCreateWithCString(const void*, const char*, uint32_t);
unsigned char CFStringGetCString(CFTypeRef, char*, long, uint32_t);
void* CFStringCreateMutableCopy(const void*, long, CFTypeRef);
void CFStringAppend(void*, CFTypeRef);
void CFStringInsert(void*, long, CFTypeRef);
void CFStringDelete(void*, CFRange);
void CFStringUppercase(void*, CFTypeRef);
long CFStringFindAndReplace(void*, CFTypeRef, CFTypeRef, CFRange, unsigned long);
CFRange CFStringFind(CFTypeRef, CFTypeRef, unsigned long);
CFGregorianDate CFAbsoluteTimeGetGregorianDate(double, void*);
double CFGregorianDateGetAbsoluteTime(CFGregorianDate, void*);
int32_t CFAbsoluteTimeGetDayOfWeek(double, void*);
uint32_t CFLocaleGetWindowsLocaleCodeFromLocaleIdentifier(CFTypeRef);
CFTypeRef CFLocaleCreateLocaleIdentifierFromWindowsLocaleCode(const void*, uint32_t);
CFTypeRef CFURLCreateWithString(const void*, CFTypeRef, CFTypeRef);
CFTypeRef CFURLCreateStringByReplacingPercentEscapes(const void*, CFTypeRef, CFTypeRef);
CFTypeRef CFURLCreateWithFileSystemPath(const void*, CFTypeRef, long, unsigned char);
CFTypeRef CFURLCreateWithFileSystemPathRelativeToBase(const void*, CFTypeRef, long, unsigned char, CFTypeRef);
CFTypeRef CFURLCopyFileSystemPath(CFTypeRef, long);
CFTypeRef CFDateCreate(const void*, double);
CFTypeRef CFBundleGetMainBundle(void);
CFTypeRef CFArrayGetValueAtIndex(CFTypeRef, long);
CFTypeRef NSSearchPathForDirectoriesInDomains(unsigned long, unsigned long, signed char);
unsigned long CFGetTypeID(CFTypeRef);
unsigned long CFStringGetTypeID(void);
unsigned long CFURLGetTypeID(void);
unsigned long CFDateGetTypeID(void);
unsigned long CFBundleGetTypeID(void);
unsigned long CFNullGetTypeID(void);
extern CFTypeRef kCFNull;

static CFTypeRef str(const char* s) { return CFStringCreateWithCString(NULL, s, 0x08000100); }
static int is(CFTypeRef s, const char* want)
{
    char text[512] = "";
    const int ok = s && CFStringGetCString(s, text, sizeof(text), 0x08000100) && strcmp(text, want) == 0;
    if (!ok) printf("     \"%s\", not \"%s\"\n", text, want);
    return ok;
}

static void strings(void)
{
    void* s = CFStringCreateMutableCopy(NULL, 0, str("one two one"));
    CFStringAppend(s, str(" end"));
    CFStringInsert(s, 0, str("> "));
    check(is(s, "> one two one end"), "a string that grows");
    CFStringDelete(s, (CFRange){0, 2});
    check(CFStringFindAndReplace(s, str("one"), str("1"), (CFRange){0, 15}, 0) == 2 && is(s, "1 two 1 end"), "found and replaced");
    check(CFStringFindAndReplace(s, str("three"), str("3"), (CFRange){0, 11}, 0) == 0 && is(s, "1 two 1 end"), "nothing to replace");
    CFStringUppercase(s, NULL);
    check(is(s, "1 TWO 1 END"), "capital letters");
    const CFRange found = CFStringFind(s, str("two"), 1);
    check(found.location == 2 && found.length == 3, "found whatever its case");
    check(CFStringFind(s, str("two"), 0).location == -1, "not found in its own case");
    check(is(CFURLCreateStringByReplacingPercentEscapes(NULL, str("a%20b%2Fc"), str("")), "a b/c"), "percent signs replaced");
}

static void calendar(void)
{
    const CFGregorianDate first = CFAbsoluteTimeGetGregorianDate(0, NULL);
    check(first.year == 2001 && first.month == 1 && first.day == 1 && first.hour == 0 && first.minute == 0 && first.second == 0,
          "the first second of 2001");
    check(CFGregorianDateGetAbsoluteTime(first, NULL) == 0 && CFAbsoluteTimeGetDayOfWeek(0, NULL) == 1, "and back; a Monday");
    const CFGregorianDate leap = {2024, 2, 29, 13, 45, 30.5};
    const CFGregorianDate back = CFAbsoluteTimeGetGregorianDate(CFGregorianDateGetAbsoluteTime(leap, NULL), NULL);
    check(back.year == 2024 && back.month == 2 && back.day == 29 && back.hour == 13 && back.minute == 45 && back.second == 30.5,
          "a leap day, there and back");
}

static void locales(void)
{
    check(CFLocaleGetWindowsLocaleCodeFromLocaleIdentifier(str("en_US")) == 0x0409 &&
              CFLocaleGetWindowsLocaleCodeFromLocaleIdentifier(str("de-DE")) == 0x0407 &&
              CFLocaleGetWindowsLocaleCodeFromLocaleIdentifier(str("de_DE@currency=EUR")) == 0x0407, "Windows' numbers of languages");
    check(is(CFLocaleCreateLocaleIdentifierFromWindowsLocaleCode(NULL, 0x0409), "en_US") &&
              is(CFLocaleCreateLocaleIdentifierFromWindowsLocaleCode(NULL, 0x0407), "de_DE"), "and the languages of the numbers");
}

// A file's place in the three styles: 0 "/a/b", 1 "Disk:a:b" (HFS), 2 "\\a\\b" (Windows).
static int goes(const char* text, long from, const char* want, long to)
{
    return is(CFURLCopyFileSystemPath(CFURLCreateWithFileSystemPath(NULL, str(text), from, 0), to), want);
}

static void places(void)
{
    check(goes("/tmp/some folder/file.dat", 0, "Macintosh HD:tmp:some folder:file.dat", 1), "a place in the HFS style");
    check(goes("Macintosh HD:tmp:some folder:file.dat", 1, "/tmp/some folder/file.dat", 0), "and back");
    check(goes("Macintosh HD:tmp:a/b", 1, "/tmp/a:b", 0) && goes("/tmp/a:b", 0, "Macintosh HD:tmp:a/b", 1), "a name with a colon");
    check(goes("/Volumes/Games/x", 0, "Games:x", 1) && goes("Games:x", 1, "/Volumes/Games/x", 0), "another disk");
    check(goes("/tmp/a", 0, "\\tmp\\a", 2) && goes("\\tmp\\a", 2, "/tmp/a", 0), "the Windows style");
    const CFTypeRef folder = CFURLCreateWithFileSystemPath(NULL, str("/tmp/base"), 0, 1);
    check(is(CFURLCopyFileSystemPath(CFURLCreateWithFileSystemPathRelativeToBase(NULL, str(":data:file"), 1, 0, folder), 0),
             "/tmp/base/data/file"), "a place from a folder on");
    // What Feral's games do: the folder's place in the HFS style, ":name" added to it, a URL of the whole.
    void* all = CFStringCreateMutableCopy(NULL, 0, CFURLCopyFileSystemPath(folder, 1));
    CFStringAppend(all, str(":file.dat"));
    check(is(CFURLCopyFileSystemPath(CFURLCreateWithFileSystemPath(NULL, all, 1, 0), 0), "/tmp/base/file.dat"),
          "a file's name added in the HFS style");
}

static void kinds(void)
{
    const CFTypeRef url = CFURLCreateWithString(NULL, str("https://example.com/a"), NULL);
    check(CFGetTypeID(url) == CFURLGetTypeID(), "the type of a URL");
    check(CFGetTypeID(kCFNull) == CFNullGetTypeID(), "the type of kCFNull");
    check(CFGetTypeID(CFDateCreate(NULL, 1)) == CFDateGetTypeID(), "the type of a date");
    check(CFGetTypeID(CFBundleGetMainBundle()) == CFBundleGetTypeID(), "the type of a bundle");
    check(CFGetTypeID(str("s")) == CFStringGetTypeID() && CFStringGetTypeID() != CFURLGetTypeID(), "the type of a string");
}

int main(void)
{
    strings();
    calendar();
    locales();
    places();
    kinds();
    char want[512];
    snprintf(want, sizeof(want), "%s/Pictures", getenv("HOME"));
    check(is(CFArrayGetValueAtIndex(NSSearchPathForDirectoriesInDomains(19, 1, 1), 0), want), "the folder of the pictures");
    exit(finish());
}
