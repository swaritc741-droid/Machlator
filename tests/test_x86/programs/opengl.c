// One OpenGL context current on two threads, as Macs allow it, and the OpenGL functions asked for by name the old way.
#include "bench.h"
typedef struct Context* CGLContextObj;
typedef struct Format* CGLPixelFormatObj;
int CGLChoosePixelFormat(const int*, CGLPixelFormatObj*, int*);
int CGLDestroyPixelFormat(CGLPixelFormatObj);
int CGLCreateContext(CGLPixelFormatObj, CGLContextObj, CGLContextObj*);
int CGLDestroyContext(CGLContextObj);
int CGLSetCurrentContext(CGLContextObj);
CGLContextObj CGLGetCurrentContext(void);
int CGLFlushDrawable(CGLContextObj);
int CGLLockContext(CGLContextObj);
int CGLUnlockContext(CGLContextObj);
int CGLSetFullScreen(CGLContextObj);
void glGenBuffers(int, uint32_t*);
void glBindBuffer(uint32_t, uint32_t);
void glBufferData(uint32_t, long, const void*, uint32_t);
void* glMapBuffer(uint32_t, uint32_t);
unsigned char glUnmapBuffer(uint32_t);
void glGetIntegerv(uint32_t, int*);
uint32_t glCreateShader(uint32_t);
void glShaderSource(uint32_t, int, const char* const*, const int*);
void glCompileShader(uint32_t);
void glGetShaderiv(uint32_t, uint32_t, int*);
void glFlush(void);
void glClearColor(float, float, float, float);
void glClear(uint32_t);
void glReadPixels(int, int, int, int, uint32_t, uint32_t, void*);
uint32_t glCheckFramebufferStatus(uint32_t);
void* dispatch_semaphore_create(long);
long dispatch_semaphore_signal(void*);
long dispatch_semaphore_wait(void*, unsigned long long);
int NSIsSymbolNameDefined(const char*);
void* NSLookupAndBindSymbol(const char*);
void* NSAddressOfSymbol(void*);
int pthread_create(void**, const void*, void* (*)(void*), void*);
int pthread_join(void*, void**);

enum { kArray = 0x8892, kArrayBinding = 0x8894, kWriteOnly = 0x88B9 };
static CGLContextObj g_context, g_other;
static uint32_t g_buffer;

static int bound(void)
{
    int id = -1;
    glGetIntegerv(kArrayBinding, &id);
    return id;
}
static int compiles(void)
{
    const char* const text = "#version 150\nvoid main() { gl_Position = vec4(0.0); }\n";
    const uint32_t shader = glCreateShader(0x8B31);
    glShaderSource(shader, 1, &text, NULL);
    glCompileShader(shader);
    int done = 0;
    glGetShaderiv(shader, 0x8B81, &done);
    return shader && done;
}
static void* second_thread(void* p)
{
    check(CGLGetCurrentContext() == NULL, "a new thread has no context");
    check(CGLSetCurrentContext(g_context) == 0, "the context of another thread becomes current here too");
    check(CGLSetCurrentContext(g_context) == 0 && CGLGetCurrentContext() == g_context, "asked for twice, it is the one told");
    CGLLockContext(g_context);
    check(compiles(), "a shader is compiled through it");
    check(bound() == 0, "the first thread's bindings are its own");
    glBindBuffer(kArray, g_buffer);
    char* const at = glMapBuffer(kArray, kWriteOnly);
    check(at && at[0] == 7, "the first thread's buffer is here");
    if (at) at[1] = 9;
    glUnmapBuffer(kArray);
    CGLUnlockContext(g_context);
    check(CGLSetCurrentContext(g_other) == 0 && CGLGetCurrentContext() == g_other && bound() == 0, "another context follows");
    if (p) CGLSetCurrentContext(g_context);  // the thread ends with it
    return NULL;
}
// The thread that draws while the first one keeps the context, as Unity's does: it has a screen of its own to draw into, and
// what it shows is the context's picture.
static void* g_ready[2];
static uint32_t g_shader;
static int painted(float red, float green)
{
    unsigned char p[4] = {9, 9, 9, 9};
    glClearColor(red, green, 0, 1);
    glClear(0x4000);
    glReadPixels(3, 3, 1, 1, 0x1908, 0x1401, p);
    if (p[0] == 9 && p[2] == 9) return 1;  // an OpenGL that draws nothing
    return p[0] == (red > 0 ? 255 : 0) && p[1] == (green > 0 ? 255 : 0) && p[2] == 0;
}
static uint32_t compile(const char* text)
{
    const uint32_t shader = glCreateShader(0x8B31);
    glShaderSource(shader, 1, &text, NULL);
    glCompileShader(shader);
    return shader;
}
static void* painter(void* p)
{
    check(CGLSetCurrentContext(g_context) == 0, "a thread that draws makes the first thread's context current");
    check(glCheckFramebufferStatus(0x8D40) == 0x8CD5, "it has a framebuffer 0");
    check(painted(1, 0), "it draws");
    CGLFlushDrawable(g_context);
    check(painted(0, 1) && glCheckFramebufferStatus(0x8D40) == 0x8CD5, "and goes on after its first frame");
    glBindBuffer(kArray, g_buffer);
    CGLFlushDrawable(g_context);
    check(CGLGetCurrentContext() == g_context && bound() == (int)g_buffer, "with the state it had");
    // Nothing here asks for an answer: the other thread does, and what this one asked for has been done by then.
    g_shader = compile("#version 150\nvoid main() { gl_Position = vec4(0.0); }\n");
    dispatch_semaphore_signal(g_ready[0]);
    dispatch_semaphore_wait(g_ready[1], ~0ull);
    check(painted(1, 1), "it draws while the first thread uses the context too");
    CGLFlushDrawable(g_context);
    return NULL;  // ends with it
}
static void frames_of_another_thread(void)
{
    g_ready[0] = dispatch_semaphore_create(0), g_ready[1] = dispatch_semaphore_create(0);
    CGLSetFullScreen(g_context);
    CGLSetCurrentContext(g_context);
    check(glCheckFramebufferStatus(0x8D40) == 0x8CD5 && painted(0, 0), "a context with a screen has a framebuffer 0");
    glBindBuffer(kArray, 0);
    void* thread;
    pthread_create(&thread, NULL, painter, NULL);
    dispatch_semaphore_wait(g_ready[0], ~0ull);
    int done = 0;
    glGetShaderiv(g_shader, 0x8B81, &done);
    check(done, "a shader the other thread has just asked to compile is compiled");
    check(CGLGetCurrentContext() == g_context && bound() == 0, "the first thread's own state stays with it");
    dispatch_semaphore_signal(g_ready[1]);
    pthread_join(thread, NULL);
    check(CGLSetCurrentContext(g_context) == 0 && painted(1, 0), "the first thread draws after the other has ended");
    CGLFlushDrawable(g_context);
    CGLSetCurrentContext(NULL);
    check(CGLSetCurrentContext(g_context) == 0 && glCheckFramebufferStatus(0x8D40) == 0x8CD5 && painted(0, 1), "and takes it again");
}
static void* third_thread(void* p)
{
    check(CGLSetCurrentContext(g_context) == 0 && bound() == (int)g_buffer, "a context the first thread has left is the real one");
    CGLFlushDrawable(g_context);
    return NULL;
}

// Two threads that take turns with one context: the lock, the context, the work, the lock left and only then the context.
// Each finds what the other left bound.
enum { kTurns = 400 };
static uint32_t g_turn_buffers[2];
static int g_expected, g_lost, g_turns;
static void* take_turns(void* p)
{
    for (int i = 0; i < kTurns; i++) {
        CGLLockContext(g_context);
        CGLLockContext(g_context);  // it may be taken twice by one thread
        CGLSetCurrentContext(g_context);
        if (bound() != g_expected) g_lost++;
        g_expected = (int)g_turn_buffers[g_turns++ & 1];
        glBindBuffer(kArray, (uint32_t)g_expected);
        CGLUnlockContext(g_context);
        if (bound() != g_expected) g_lost++;
        CGLUnlockContext(g_context);
        CGLSetCurrentContext(NULL);
    }
    return NULL;
}
static void* g_asks;
static void* wants_it(void* p)
{
    CGLLockContext(g_context);
    dispatch_semaphore_signal(g_asks);
    check(CGLSetCurrentContext(g_context) == 0 && CGLGetCurrentContext() == g_context, "a context its thread keeps is had all the same");
    CGLUnlockContext(g_context);
    CGLSetCurrentContext(NULL);
    return NULL;
}
static void turns(void)
{
    CGLSetCurrentContext(g_context);
    glGenBuffers(2, g_turn_buffers);
    g_expected = bound();
    CGLSetCurrentContext(NULL);
    void* thread[2];
    for (int i = 0; i < 2; i++) pthread_create(&thread[i], NULL, take_turns, NULL);
    for (int i = 0; i < 2; i++) pthread_join(thread[i], NULL);
    char what[96];
    snprintf(what, sizeof what, "threads that take turns with a context find its state (%d of %d lost)", g_lost, g_turns);
    check(g_turns == 2 * kTurns && g_lost == 0, what);
    // One that keeps it, and wants the lock itself while the other waits for the context.
    g_asks = dispatch_semaphore_create(0);
    CGLSetCurrentContext(g_context);
    pthread_create(&thread[0], NULL, wants_it, NULL);
    dispatch_semaphore_wait(g_asks, ~0ull);
    CGLLockContext(g_context);
    CGLUnlockContext(g_context);
    pthread_join(thread[0], NULL);
    glBindBuffer(kArray, g_buffer);
}

int main(void)
{
    const int want[] = {99 /* profile */, 0x3200, 8 /* color */, 24, 12 /* depth */, 24, 5 /* double buffer */, 0};
    CGLPixelFormatObj format = NULL;
    int count = 0;
    check(CGLChoosePixelFormat(want, &format, &count) == 0 && format, "a pixel format");
    check(CGLCreateContext(format, NULL, &g_context) == 0 && CGLCreateContext(format, g_context, &g_other) == 0, "two contexts that share");
    CGLDestroyPixelFormat(format);
    check(CGLSetCurrentContext(g_context) == 0, "the first is current");
    glGenBuffers(1, &g_buffer);
    glBindBuffer(kArray, g_buffer);
    const char bytes[4] = {7, 0, 0, 0};
    glBufferData(kArray, sizeof bytes, bytes, 0x88E4);
    void* thread;
    for (int i = 0; i < 2; i++) {
        pthread_create(&thread, NULL, second_thread, (void*)(long)i);
        pthread_join(thread, NULL);
    }
    check(CGLGetCurrentContext() == g_context && bound() == (int)g_buffer, "the first thread's state is as it was");
    const char* const at = glMapBuffer(kArray, kWriteOnly);
    check(at && at[1] == 9, "and it sees what the other wrote");
    glUnmapBuffer(kArray);
    CGLSetCurrentContext(NULL);
    pthread_create(&thread, NULL, third_thread, NULL);
    pthread_join(thread, NULL);
    check(CGLSetCurrentContext(g_context) == 0 && bound() == (int)g_buffer, "a thread that ended has left it");

    check(NSIsSymbolNameDefined("_glGenTextures") && NSIsSymbolNameDefined("_glGetStringi"), "OpenGL functions are defined names");
    check(!NSIsSymbolNameDefined("_glNoFunctionOfThisName") && !NSLookupAndBindSymbol("_glNoFunctionOfThisName"), "a name nobody has is not");
    void (*const integer)(uint32_t, int*) = (void (*)(uint32_t, int*))NSAddressOfSymbol(NSLookupAndBindSymbol("_glGetIntegerv"));
    int id = 0;
    if (integer) integer(kArrayBinding, &id);
    check(id == (int)g_buffer, "one found by name works");
    turns();
    frames_of_another_thread();

    CGLSetCurrentContext(NULL);
    CGLDestroyContext(g_context);
    CGLDestroyContext(g_other);
    return finish();
}