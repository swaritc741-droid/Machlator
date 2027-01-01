// Code a program makes and changes through the Mach calls: what they say of a page is what the program gave it, whatever
// the kernel's page tables hold. Harmony (mods of Unity games) asks for a page's rights, adds "writable" and sets them, then
// writes a jump into a method; 7 Days to Die lost the right to run the other methods of that page (2026-12-30).
// Only for Intel (the code below is; %%rax).
#include "bench.h"

void* mmap(void*, size_t, int, int, int, long long);
int mprotect(void*, size_t, int);
int munmap(void*, size_t);
extern uint32_t mach_task_self_;
int mach_vm_region_recurse(uint32_t, uint64_t*, uint64_t*, uint32_t*, void*, uint32_t*);
int mach_vm_region(uint32_t, uint64_t*, uint64_t*, int, void*, uint32_t*, uint32_t*);
int mach_vm_protect(uint32_t, uint64_t, uint64_t, int, int);
int mach_vm_map(uint32_t, uint64_t*, uint64_t, uint64_t, int, uint32_t, uint64_t, int, int, int, int);
int mach_vm_remap(uint32_t, uint64_t*, uint64_t, uint64_t, int, uint32_t, uint64_t, int, int*, int*, int);
int mach_vm_allocate(uint32_t, uint64_t*, uint64_t, int);
int mach_vm_deallocate(uint32_t, uint64_t, uint64_t);
int mach_vm_write(uint32_t, uint64_t, uintptr_t, uint32_t);
void sys_icache_invalidate(void*, size_t);

typedef int (*Fn)(int);
enum { R = 1, W = 2, X = 4, kPage = 4096 };

// mov eax, edi; add eax, n; ret
static void put(uint8_t* at, uint8_t n)
{
    const uint8_t code[] = {0x89, 0xf8, 0x83, 0xc0, n, 0xc3};
    memcpy(at, code, sizeof code);
}

static int region(const void* at, uint64_t* from, uint64_t* size)
{
    int info[19] = {0};
    uint32_t count = 12, depth = 1 << 30;
    *from = (uint64_t)at;
    if (mach_vm_region_recurse(mach_task_self_, from, size, &depth, info, &count)) return -1;
    return info[0];
}

// as Harmony does it: the page is made writable when it is not, and the first function becomes a jump to `to`
static void detour(uint8_t* at, const void* to)
{
    uint64_t from, size;
    const int rights = region(at, &from, &size);
    if (!(rights & W)) mach_vm_protect(mach_task_self_, (uint64_t)at & ~(uint64_t)(kPage - 1), kPage, 0, rights | W);
    const uint8_t jump[] = {0xff, 0x25, 0, 0, 0, 0};  // jmp [rip]
    memcpy(at, jump, sizeof jump);
    memcpy(at + 6, &to, 8);
    sys_icache_invalidate(at, 14);
}

int main(void)
{
    uint64_t from, size;
    uint8_t* p = mmap(0, 16 * kPage, R | W | X, 0x1002, -1, 0);
    for (int i = 0; i < 16; i++) put(p + i * kPage, 5), put(p + i * kPage + 64, 7);
    check(((Fn)p)(1) == 6 && ((Fn)(p + 64))(1) == 8, "code on a page that may be written");
    int rights = region(p, &from, &size);
    check(rights == (R | W | X), "it may still be written and run once it has run");
    check(from <= (uint64_t)p && from + size >= (uint64_t)p + 16 * kPage, "and is one region with the pages that have not");
    detour(p, p + kPage + 64);
    check(((Fn)p)(1) == 8, "a changed function");
    check(((Fn)(p + 64))(1) == 8 && ((Fn)(p + 80 - 16))(2) == 9, "the one beside it still runs");
    check(region(p, &from, &size) == (R | W | X), "nothing else about the page has changed");

    check(mprotect(p, 16 * kPage, R | X) == 0 && region(p, &from, &size) == (R | X), "code that may not be written");
    detour(p + 2 * kPage, p + kPage);
    check(((Fn)(p + 2 * kPage))(1) == 6 && ((Fn)(p + 2 * kPage + 64))(1) == 8, "changed after it was made writable");
    check(region(p + 2 * kPage, &from, &size) == (R | W | X) && from == (uint64_t)p + 2 * kPage && size == kPage,
          "that page alone may be written now");
    check(region(p + 3 * kPage, &from, &size) == (R | X), "the next one may not");

    int info[9];
    uint32_t count = 9, object = 0;
    from = (uint64_t)&main;
    check(mach_vm_region(mach_task_self_, &from, &size, 9, info, &count, &object) == 0 && info[0] == (R | X), "the program's own code");
    static int number = 3;
    check(region(&number, &from, &size) == (R | W), "its data");

    uint64_t q = 0;
    check(mach_vm_map(mach_task_self_, &q, 2 * kPage, 0, 1, 0, 0, 1, R | W | X, R | W | X, 1) == 0, "a page for code from mach_vm_map");
    put((uint8_t*)q, 20);
    check(((Fn)q)(1) == 21, "runs what is written there");
    check(region((void*)q, &from, &size) == (R | W | X), "and says so");
    put((uint8_t*)q, 21);
    check(((Fn)q)(1) == 22, "also after a change");
    const uint8_t more = 30;
    check(mach_vm_write(mach_task_self_, q + 4, (uintptr_t)&more, 1) == 0 && ((Fn)q)(1) == 31, "a change through mach_vm_write");
    detour(p + 64, (void*)q);
    check(((Fn)(p + 64))(1) == 31, "a function that goes on there");

    uint64_t second = 0;
    int now = 0, most = 0;
    check(mach_vm_remap(mach_task_self_, &second, kPage, 0, 1, mach_task_self_, (uint64_t)p + 3 * kPage, 0, &now, &most, 1) == 0 &&
              now == (R | X), "a second place for code");
    check(second && ((Fn)second)(1) == 6 && ((Fn)(second + 64))(1) == 8, "runs there too");

    uint64_t fixed = (uint64_t)p + 4 * kPage;
    check(((Fn)fixed)(1) == 6 && mach_vm_allocate(mach_task_self_, &fixed, kPage, 0x4000) == 0 && *(uint8_t*)fixed == 0 &&
              region((void*)fixed, &from, &size) == (R | W), "new memory in the place of code is not code");
    check(((Fn)(p + 5 * kPage))(1) == 6, "the code behind it is");
    check(mach_vm_deallocate(mach_task_self_, q, 2 * kPage) == 0 && munmap(p, 16 * kPage) == 0, "given back");
    return finish();
}
