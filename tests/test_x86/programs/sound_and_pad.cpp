// More of what single games asked for (0.6.64): macOS' OpenAL and a controller that is there while the game starts, whose
// values come through the device itself (Gear Up), and a wchar_t* that is thrown (Borderlands 2).
#include "bench.h"
extern "C" {
void* alcOpenDevice(const char*);
char alcCloseDevice(void*);
void* alcCreateContext(void*, const int*);
char alcMakeContextCurrent(void*);
void alcDestroyContext(void*);
const char* alcGetString(void*, int);
void* alGetProcAddress(const char*);
int alGetError(void);
void alGenBuffers(int, unsigned*);
void alDeleteBuffers(int, const unsigned*);
void alBufferData(unsigned, int, const void*, int, int);
void alGenSources(int, unsigned*);
void alDeleteSources(int, const unsigned*);
void alSourcef(unsigned, int, float);
void alSource3f(unsigned, int, float, float, float);
void alSourcei(unsigned, int, int);
void alGetSourcei(unsigned, int, int*);
void alGetSourcef(unsigned, int, float*);
void alGetSource3f(unsigned, int, float*, float*, float*);
void alSourceQueueBuffers(unsigned, int, const unsigned*);
void alSourceUnqueueBuffers(unsigned, int, unsigned*);
void alSourceStop(unsigned);
void alListenerf(int, float);
void alGetListenerf(int, float*);

typedef const void* CFTypeRef;
extern const CFTypeRef kCFRunLoopDefaultMode;
void* CFRunLoopGetCurrent(void);
int CFRunLoopRunInMode(CFTypeRef, double, unsigned char);
void* IOHIDManagerCreate(const void*, uint32_t);
int IOHIDManagerOpen(void*, uint32_t);
void IOHIDManagerSetDeviceMatchingMultiple(void*, CFTypeRef);
void IOHIDManagerRegisterDeviceMatchingCallback(void*, void (*)(void*, int, void*, void*), void*);
void IOHIDManagerScheduleWithRunLoop(void*, void*, CFTypeRef);
void IOHIDDeviceRegisterInputValueCallback(void*, void (*)(void*, int, void*, void*), void*);
void* IOHIDValueGetElement(void*);
long IOHIDValueGetIntegerValue(void*);
uint32_t IOHIDElementGetUsagePage(void*);
uint32_t IOHIDElementGetUsage(void*);
void bench_pad_present(void);
void bench_pad_press(void);
unsigned TickCount(void);
int GetCurrentProcess(void*);
int GetProcessPID(const void*, int*);
int getpid(void);
}

static void test_openal()
{
    check(!strcmp(alcGetString(nullptr, 0x1004), "Built-in Output"), "the default device has a name");
    void* const device = alcOpenDevice(nullptr);
    void* const context = alcCreateContext(device, nullptr);
    check(device && context && alcMakeContextCurrent(context), "device and context");
    alListenerf(0x100A, 0.75f);
    float v = 0, x = 0, y = 0, z = 0;
    alGetListenerf(0x100A, &v);
    check(v == 0.75f, "the listener's gain");
    unsigned source = 0, buffers[2] = {}, back = 0;
    alGenSources(1, &source);
    alGenBuffers(2, buffers);
    check(source && buffers[0] && buffers[1] && alGetError() == 0, "names");
    alSource3f(source, 0x1004, 1.5f, -2.0f, 3.25f);
    alGetSource3f(source, 0x1004, &x, &y, &z);
    check(x == 1.5f && y == -2.0f && z == 3.25f, "a position");
    alSourcef(source, 0x1003, 1.25f);
    alGetSourcef(source, 0x1003, &v);
    check(v == 1.25f, "a pitch");
    static short sound[64];
    alBufferData(buffers[0], 0x1101, sound, sizeof(sound), 22050);
    alBufferData(buffers[1], 0x1103, sound, sizeof(sound), 44100);
    alSourceQueueBuffers(source, 2, buffers);
    int n = 0, state = 0;
    alGetSourcei(source, 0x1015, &n);
    alGetSourcei(source, 0x1010, &state);
    check(n == 2 && state == 0x1011 && alGetError() == 0, "two buffers wait, nothing played yet");
    alSourceUnqueueBuffers(source, 1, &back);
    check(alGetError() == 0xA003, "a buffer that was not played stays in the queue");
    alDeleteBuffers(1, buffers);
    check(alGetError() == 0xA004, "and is not deleted");
    using Function = int (*)(void);
    alSourcef(source, 0x7777, 1.0f);
    check(reinterpret_cast<Function>(alGetProcAddress("alGetError"))() == 0xA002, "a function by its name");
    alDeleteSources(1, &source);
    alDeleteBuffers(2, buffers);
    check(alGetError() == 0, "all deleted");
    alcMakeContextCurrent(nullptr);
    alcDestroyContext(context);
    check(alcCloseDevice(device), "closed");
}

static int g_devices, g_presses;
static void on_value(void*, int, void*, void* value)
{
    void* const element = IOHIDValueGetElement(value);
    if (IOHIDElementGetUsagePage(element) == 9 && IOHIDValueGetIntegerValue(value) != 0) g_presses += 1;
}
static void on_device(void*, int, void*, void* device)
{
    g_devices++;
    IOHIDDeviceRegisterInputValueCallback(device, on_value, nullptr);
}
static void test_pad()
{
    bench_pad_present();
    void* const manager = IOHIDManagerCreate(nullptr, 0);
    IOHIDManagerSetDeviceMatchingMultiple(manager, nullptr);
    IOHIDManagerRegisterDeviceMatchingCallback(manager, on_device, nullptr);
    IOHIDManagerScheduleWithRunLoop(manager, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    check(IOHIDManagerOpen(manager, 0) == 0, "IOHIDManagerOpen");
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, 0);
#ifdef __x86_64__
    check(g_devices == 1, "an Intel program finds the player's controller while it starts");
#endif
    bench_pad_press();
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, 0);
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, 0);
    check(g_devices == 1, "one controller");
#ifdef __x86_64__
    check(g_presses == 1, "the pressed button comes through the device");
#endif
}

static void test_throw()
{
    static wchar_t text[] = L"History";
    int caught = 0;
    try {
        wchar_t* p = text;
        throw p;
    } catch (const char*) {
        caught = 1;
    } catch (wchar_t* p) {
        caught = p == text ? 2 : 3;
    }
    check(caught == 2, "a thrown wchar_t* is caught as one");
}

static void test_carbon()
{
    unsigned number[2];
    int pid = 0;
    check(GetCurrentProcess(number) == 0 && GetProcessPID(number, &pid) == 0 && pid == getpid(), "GetProcessPID");
    check(TickCount() != 0, "TickCount");
}

extern "C" int main()
{
    test_openal();
    test_throw();
    test_carbon();
    test_pad();
    return finish();
}
