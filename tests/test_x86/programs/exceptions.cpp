// C++ exceptions of an Intel program: thrown and caught in its own code, through frames of the runtime, with
// destructors on the way, and what the C++ library's border does with objects of the program.
#include "bench.h"
extern "C" {
void qsort(void*, size_t, size_t, int (*)(const void*, const void*));
long bench_call_back(long (*fn)(long, void*), long n, void* arg);
int pthread_create(void**, const void*, void* (*)(void*), void*);
int pthread_join(void*, void**);
}
namespace std {
class type_info {
public:
    virtual ~type_info();
    const char* text;
};
class exception {
public:
    exception() noexcept {}
    virtual ~exception() noexcept;
    virtual const char* what() const noexcept;
};
class bad_alloc : public exception {
public:
    bad_alloc() noexcept;
    virtual ~bad_alloc() noexcept;
    virtual const char* what() const noexcept;
};
class exception_ptr {
    void* p = nullptr;
public:
    exception_ptr() noexcept {}
    exception_ptr(const exception_ptr&) noexcept;
    ~exception_ptr() noexcept;
    bool some() const { return p != nullptr; }
};
exception_ptr current_exception() noexcept;
[[noreturn]] void rethrow_exception(exception_ptr);
int uncaught_exceptions() noexcept;
using terminate_handler = void (*)();
terminate_handler set_terminate(terminate_handler) noexcept;
inline namespace __1 {
class __shared_count {
protected:
    long owners;
    virtual ~__shared_count();
    virtual void __on_zero_shared() noexcept = 0;
public:
    explicit __shared_count(long n = 0) noexcept : owners(n) {}
};
class __shared_weak_count : private __shared_count {
    long weak;
public:
    explicit __shared_weak_count(long n = 0) noexcept : __shared_count(n), weak(n) {}
protected:
    virtual ~__shared_weak_count();
public:
    void add_shared() noexcept { __atomic_fetch_add(&owners, 1, __ATOMIC_RELAXED); }
    void add_weak() noexcept { __atomic_fetch_add(&weak, 1, __ATOMIC_RELAXED); }
    void release_shared() noexcept
    {
        if (__atomic_fetch_add(&owners, -1, __ATOMIC_ACQ_REL) == 0) {
            on_zero();
            __release_weak();
        }
    }
    void on_zero() noexcept { __on_zero_shared(); }
    void __release_weak() noexcept;
    __shared_weak_count* lock() noexcept;
    virtual const void* __get_deleter(const type_info&) const noexcept;
private:
    virtual void __on_zero_shared_weak() noexcept = 0;
};
}
}

static int g_destroyed;
struct Guard {
    int add;
    explicit Guard(int n) : add(n) {}
    ~Guard() { g_destroyed += add; }
};
struct Base { virtual ~Base() {} virtual int id() const { return 1; } int a = 10; };
struct Other { virtual ~Other() {} int b = 20; };
struct Both : Other, Base { int id() const override { return 2; } int c = 30; };
struct Mine : std::exception {
    int code;
    explicit Mine(int c) : code(c) {}
    const char* what() const noexcept override { return "mine"; }
};

[[gnu::noinline]] static int thrower(int kind)
{
    Guard g(1);
    switch (kind) {
        case 1: throw 42;
        case 2: throw Mine(7);
        case 3: throw Both();
        case 4: throw "text";
        case 5: throw 2.5;
        default: return kind;
    }
}
[[gnu::noinline]] static int deep(int n, int kind)
{
    Guard g(1);
    volatile char room[200];
    room[n % 200] = 1;
    if (n == 0) return thrower(kind);
    return deep(n - 1, kind) + room[n % 200];
}
[[gnu::noinline]] static int catcher(int kind)
{
    try {
        return deep(5, kind);
    } catch (int v) {
        return v;
    } catch (const std::exception& e) {
        return e.what()[0] == 'm' ? static_cast<const Mine&>(e).code : -1;
    } catch (const Base& b) {
        return b.id() * 100 + b.a;
    } catch (const char* t) {
        return t[0];
    } catch (...) {
        return -5;
    }
}
static int compare_and_throw(const void* a, const void* b)
{
    const int x = *static_cast<const int*>(a), y = *static_cast<const int*>(b);
    if (x == 13 || y == 13) throw Mine(13);
    return x - y;
}
struct Down { long left; int code; };
static long back(long, void* arg)
{
    Guard g(1000);
    auto* const d = static_cast<Down*>(arg);
    const long mine = d->left--;
    if (mine == 0) throw Mine(d->code);
    try {
        return bench_call_back(back, 1, d);
    } catch (const Mine& m) {
        if (mine == 2) return m.code;
        throw;
    }
}
static int rethrown()
{
    int seen = 0;
    try {
        try {
            throw Mine(3);
        } catch (Mine& m) {
            m.code += 4;
            seen++;
            throw;
        }
    } catch (const Mine& m) {
        return m.code * 10 + seen;
    }
}
static int nested()
{
    try {
        throw 1;
    } catch (int a) {
        try {
            throw Mine(a + 1);
        } catch (const Mine& m) {
            try {
                throw 30.0;
            } catch (double d) {
                return a * 100 + m.code * 10 + static_cast<int>(d) / 10;
            }
        }
    }
}
static void* on_a_thread(void* arg)
{
    long sum = 0;
    for (int i = 0; i < 200; i++) sum += catcher(1 + i % 5) > 0;
    *static_cast<long*>(arg) = sum;
    return nullptr;
}
static int carried()
{
    std::exception_ptr kept;
    try {
        throw Mine(55);
    } catch (...) {
        std::exception_ptr now = std::current_exception();
        if (!now.some()) return 1;
        try {
            std::rethrow_exception(now);
        } catch (const Mine& m) {
            return m.code;
        }
    }
    return 2;
}
static int g_gone;
struct Counted final : std::__1::__shared_weak_count {
    int tag = 5;
    ~Counted() override {}
    void __on_zero_shared() noexcept override { g_gone += 1; }
    void __on_zero_shared_weak() noexcept override { g_gone += 100; delete this; }
};
static void at_the_end()
{
    printf("ok   the program's terminate handler\n");
    exit(finish());
}
static int no_way_out() noexcept
{
    return deep(3, 1);
}

extern "C" int main()
{
    check(catcher(9) >= 9, "nothing thrown");
    g_destroyed = 0;
    check(catcher(1) == 42, "an int through seven frames");
    check(g_destroyed == 7, "with every destructor");
    check(catcher(2) == 7, "a class of its own under std::exception");
    check(catcher(3) == 210, "a base that is not the first one");
    check(catcher(4) == 't', "a string literal");
    check(catcher(5) == -5, "catch (...)");
    check(rethrown() == 71, "thrown again");
    check(nested() == 123, "exceptions in handlers");
    int list[] = {5, 1, 13, 2, 9};
    int got = 0;
    try {
        qsort(list, 5, sizeof(int), compare_and_throw);
    } catch (const Mine& m) {
        got = m.code;
    }
    check(got == 13, "through qsort of the runtime");
    g_destroyed = 0;
    Down down{5, 9};
    check(bench_call_back(back, 1, &down) == 9, "through several calls back and forth");
    check(g_destroyed == 6000, "with the destructors between them");
    try {
        got = 0;
        void* volatile p = ::operator new(~size_t{0} >> 2);
        got = p != nullptr;
    } catch (const std::bad_alloc& e) {
        got = 77;
    }
    check(got == 77, "std::bad_alloc of the runtime");
    check(carried() == 55, "std::exception_ptr");
    check(std::uncaught_exceptions() == 0, "none is left");
    void* threads[4];
    long sums[4] = {};
    for (int i = 0; i < 4; i++) pthread_create(&threads[i], nullptr, on_a_thread, &sums[i]);
    for (void* t : threads) pthread_join(t, nullptr);
    check(sums[0] == 160 && sums[1] == 160 && sums[2] == 160 && sums[3] == 160, "on four threads at once");
    Base* b = new Both;
    check(dynamic_cast<Both*>(b)->c == 30 && dynamic_cast<Other*>(b)->b == 20, "dynamic_cast");
    delete b;
    for (int i = 0; i < 1000; i++) {
        auto* c = new Counted;
        c->add_shared();
        c->add_weak();
        c->release_shared();
        if (c->lock() != c) got = 0;
        c->release_shared();
        c->release_shared();
        if (c->lock()) got = 0;
        c->__release_weak();
    }
    check(got == 77 && g_gone == 101000, "the counters of std::shared_ptr");
    std::set_terminate(at_the_end);
    no_way_out();
    return 9;
}
