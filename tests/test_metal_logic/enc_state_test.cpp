// An encoder's state apart from its object (runtime/graphics/metal/metal_runtime_enc_state.hpp), on a PC: the pool's
// blocks, the lifetime rule the runtime's code rests on (the state goes when the command buffer lets the encoder go,
// whoever still holds the object; a call that comes later does nothing and never reaches a block that was given back),
// threads that make encoders while another gives states back, and what an encoder costs to make and to let go this way
// against the one block it used to be.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "graphics/metal/metal_runtime_enc_state.hpp"

using namespace machlator::gfx::metal;

namespace {

int g_failed = 0;
#define CHECK(cond, ...)                                    \
    do {                                                    \
        if (!(cond)) {                                      \
            ++g_failed;                                     \
            std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            std::printf(__VA_ARGS__);                       \
            std::printf("\n");                              \
        }                                                   \
    } while (0)

using Sel = const char*;

// As the runtime's encoder object: it comes from calloc and is freed as memory (the Objective-C runtime's objects), a
// header of 32 bytes before it.
constexpr size_t kHeader = 32;
struct Object {
    void* isa;
    void* cmd_buf;
    std::atomic<void*> state;
    uint8_t kind;
};
// As a render encoder's state on arm64: 7992 bytes.
struct State {
    Object* obj;
    void* cmd_buf;
    uint64_t draws;
    uint32_t owner;  // which encoder wrote here (the thread test)
    uint8_t tables[7992 - 28];
};
static_assert(sizeof(State) == 7992);

Object* new_object() { return static_cast<Object*>(static_cast<void*>(static_cast<char*>(std::calloc(1, kHeader + sizeof(Object))) + kHeader)); }
void free_object(Object* o) { std::free(static_cast<char*>(static_cast<void*>(o)) - kHeader); }

State* new_encoder(enc_state::Pool& pool, void* cb) {
    Object* const o = new_object();
    auto* const s = static_cast<State*>(pool.take());
    s->obj = o;
    s->cmd_buf = cb;
    o->cmd_buf = cb;
    o->state.store(s, std::memory_order_release);
    return s;
}
// What the command buffer does with an encoder it kept, and what the object's own end does.
bool let_go(enc_state::Pool& pool, Object* o) {
    void* const s = enc_state::detach(o);
    if (!s) return false;
    pool.give(s);
    return true;
}

bool all_zero(const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    for (size_t i = 0; i < n; ++i) {
        if (b[i]) return false;
    }
    return true;
}

// Methods, as the runtime registers them: functions of the state.
std::atomic<int> g_calls{0};  // the threads' test calls methods from several threads
template <auto Fn>
constexpr auto kMethod = &enc_state::Call<Object, State, Fn>::run;
int m_draw(State* s, Sel, int n) {
    ++g_calls;
    s->draws += static_cast<uint64_t>(n);
    return n;
}
struct Size3 {
    uint64_t w, h, d;
};

void test_pool() {
    enc_state::Pool pool(sizeof(State), 2);
    void* a = pool.take();
    CHECK(all_zero(a, sizeof(State)), "a new block is not zero");
    std::memset(a, 0xAB, sizeof(State));
    void* b = pool.take();
    void* c = pool.take();
    std::memset(b, 0xCD, sizeof(State));
    std::memset(c, 0xEF, sizeof(State));
    enc_state::PoolStats st = pool.stats();
    CHECK(st.made == 3 && st.in_use == 3 && st.pooled == 0 && st.reused == 0, "three blocks out: made %llu in use %u",
          static_cast<unsigned long long>(st.made), st.in_use);
    pool.give(a);
    pool.give(b);
    pool.give(c);  // the pool keeps two
    st = pool.stats();
    CHECK(st.in_use == 0 && st.pooled == 2 && st.freed == 1, "after three came back: in use %u, kept %u, freed %llu", st.in_use,
          st.pooled, static_cast<unsigned long long>(st.freed));
    void* d = pool.take();
    void* e = pool.take();
    CHECK((d == a || d == b) && (e == a || e == b) && d != e, "the kept blocks are not the ones handed out again");
    CHECK(all_zero(d, sizeof(State)) && all_zero(e, sizeof(State)), "a block that was used comes back with its old contents");
    void* f = pool.take();  // the pool is empty again
    CHECK(all_zero(f, sizeof(State)), "a block made when the pool is empty is not zero");
    st = pool.stats();
    CHECK(st.reused == 2 && st.made == 4 && st.in_use == 3 && st.pooled == 0, "reused %llu made %llu",
          static_cast<unsigned long long>(st.reused), static_cast<unsigned long long>(st.made));
    pool.give(d);
    pool.give(e);
    pool.give(f);
    pool.give(nullptr);  // nothing
    CHECK(pool.stats().in_use == 0, "blocks still counted as out");

    enc_state::Pool tiny(1, 4);  // smaller than the pool's own link: still a block that can be kept
    void* t = tiny.take();
    tiny.give(t);
    CHECK(tiny.block_bytes() >= sizeof(void*) && tiny.take() == t, "a tiny block is not kept");
    tiny.give(t);
}

// The rule: a method runs with the state while the encoder has one, and not at all afterwards.
void test_calls() {
    enc_state::Pool pool(sizeof(State), 8);
    int cb = 0;
    State* s = new_encoder(pool, &cb);
    Object* o = s->obj;
    g_calls = 0;
    CHECK(kMethod<&m_draw>(o, "draw:", 3) == 3 && g_calls == 1 && s->draws == 3, "a method does not reach the state");
    CHECK(kMethod<+[](State* st, Sel, int a, Size3 big) -> uint64_t { return st->draws + static_cast<uint64_t>(a) + big.d; }>(
              o, "sum", 4, Size3{1, 2, 30}) == 37,
          "a method with a structure argument");
    CHECK(kMethod<&m_draw>(nullptr, "draw:", 3) == 0 && g_calls == 1, "a message to nil ran the method");

    CHECK(let_go(pool, o), "the state was not there to give back");
    CHECK(!let_go(pool, o), "the state was given back twice");
    CHECK(pool.stats().in_use == 0 && pool.stats().pooled == 1, "the block is not in the pool");
    // Calls after that: nothing runs, the answers are zero of each kind.
    CHECK(kMethod<&m_draw>(o, "draw:", 3) == 0 && g_calls == 1, "a method ran without a state");
    CHECK(kMethod<+[](State* st, Sel) -> void* { ++g_calls; return st; }>(o, "device") == nullptr, "an object answer");
    CHECK(!kMethod<+[](State*, Sel) -> bool { ++g_calls; return true; }>(o, "flag"), "a yes / no answer");
    const Size3 z = kMethod<+[](State*, Sel) -> Size3 { ++g_calls; return {7, 8, 9}; }>(o, "size");
    CHECK(z.w == 0 && z.h == 0 && z.d == 0, "a structure answer");
    kMethod<+[](State* st, Sel) { ++g_calls; st->draws = 99; }>(o, "endEncoding");
    CHECK(g_calls == 1, "%d methods ran without a state", g_calls.load() - 1);

    // The next encoder gets the block: the old object does not reach it.
    State* s2 = new_encoder(pool, &cb);
    CHECK(s2 == s, "the block was not handed out again");
    CHECK(s2->draws == 0 && all_zero(s2->tables, sizeof(s2->tables)), "the next encoder's state is not empty");
    kMethod<&m_draw>(s2->obj, "draw:", 5);
    kMethod<&m_draw>(o, "draw:", 1000);  // the old object, held by a thread without a pool
    CHECK(s2->draws == 5 && g_calls == 2, "the old object's call reached the next encoder's state (draws %llu)",
          static_cast<unsigned long long>(s2->draws));
    CHECK(enc_state::of<State>(o) == nullptr && enc_state::of<State>(s2->obj) == s2, "of()");
    Object* o2 = s2->obj;
    let_go(pool, o2);
    free_object(o2);
    free_object(o);
}

// A thread without an autorelease pool: every object it was given stays until the thread ends. What stays is the
// objects; the states are a handful of blocks that go round.
void test_thread_without_pool() {
    enc_state::Pool pool(sizeof(State), 256);
    std::vector<Object*> held;  // what the thread's "pool" never releases
    const int kBuffers = 2000, kEncoders = 3, kInFlight = 3;
    std::vector<std::vector<Object*>> in_flight;  // command buffers the GPU has not completed
    int cb = 0;
    for (int b = 0; b < kBuffers; ++b) {
        std::vector<Object*> encoders;
        for (int e = 0; e < kEncoders; ++e) {
            State* s = new_encoder(pool, &cb);
            CHECK(s->draws == 0, "command buffer %d: an encoder starts with %llu draws", b, static_cast<unsigned long long>(s->draws));
            kMethod<&m_draw>(s->obj, "draw:", e + 1);
            std::memset(s->tables, 0x5A, sizeof(s->tables));
            encoders.push_back(s->obj);
            held.push_back(s->obj);
        }
        in_flight.push_back(std::move(encoders));
        if (in_flight.size() > kInFlight) {  // the oldest completes: it lets its encoders go
            for (Object* o : in_flight.front()) let_go(pool, o);
            in_flight.erase(in_flight.begin());
        }
    }
    for (auto& encoders : in_flight) {
        for (Object* o : encoders) let_go(pool, o);
    }
    const enc_state::PoolStats st = pool.stats();
    const size_t before = held.size() * (kHeader + sizeof(State) + 8);  // the whole encoder in each object, as it was
    const size_t now = held.size() * (kHeader + sizeof(Object)) + static_cast<size_t>(st.pooled) * sizeof(State);
    std::printf("thread without a pool: %zu encoders held; as one block each %.1f MiB, now %.2f MiB (%zu bytes an object, "
                "%u states kept for the next ones, %llu blocks made in all)\n",
                held.size(), static_cast<double>(before) / 1048576.0, static_cast<double>(now) / 1048576.0,
                kHeader + sizeof(Object), st.pooled, static_cast<unsigned long long>(st.made));
    CHECK(st.in_use == 0, "%u states still out", st.in_use);
    CHECK(st.made <= static_cast<uint64_t>((kInFlight + 1) * kEncoders), "%llu blocks made for %d encoders alive at a time",
          static_cast<unsigned long long>(st.made), (kInFlight + 1) * kEncoders);
    CHECK(now * 20 < before, "what the thread holds did not shrink: %zu of %zu bytes", now, before);
    g_calls = 0;
    for (Object* o : held) {
        CHECK(enc_state::of<State>(o) == nullptr, "an object still has a state");
        kMethod<&m_draw>(o, "draw:", 1);
    }
    CHECK(g_calls == 0, "%d late calls ran", g_calls.load());
    for (Object* o : held) free_object(o);
}

// An encoder that no command buffer kept: its state goes with the object. And an object whose state went first.
void test_object_end() {
    enc_state::Pool pool(sizeof(State), 4);
    State* s = new_encoder(pool, nullptr);
    Object* o = s->obj;
    let_go(pool, o);  // the object's destructor
    free_object(o);
    CHECK(pool.stats().in_use == 0 && pool.stats().pooled == 1, "the state did not come back with the object");
}

// Recording threads make encoders and use them; one thread gives the states back, as the completion thread does. No
// block is ever in two encoders' hands, and every one starts as zeros.
void test_threads() {
    enc_state::Pool pool(sizeof(State), 16);
    std::mutex mtx;
    std::vector<Object*> done;  // encoders of command buffers the GPU completed
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::atomic<uint32_t> next_owner{1};
    const int kThreads = 4, kEach = 3000;
    std::vector<std::thread> rec;
    for (int t = 0; t < kThreads; ++t) {
        rec.emplace_back([&] {
            int cb = 0;
            for (int i = 0; i < kEach; ++i) {
                State* s = new_encoder(pool, &cb);
                if (s->owner != 0 || s->draws != 0 || s->tables[100] != 0) bad.fetch_add(1);
                const uint32_t me = next_owner.fetch_add(1);
                s->owner = me;
                s->tables[100] = 1;
                for (int k = 0; k < 4; ++k) {
                    kMethod<&m_draw>(s->obj, "draw:", 1);
                    if (s->owner != me) bad.fetch_add(1);  // another encoder got this block while it was in use
                }
                if (s->draws != 4) bad.fetch_add(1);
                std::lock_guard lock(mtx);
                done.push_back(s->obj);
            }
        });
    }
    std::thread completion([&] {
        for (;;) {
            std::vector<Object*> batch;
            {
                std::lock_guard lock(mtx);
                batch.swap(done);
            }
            for (Object* o : batch) {
                let_go(pool, o);
                free_object(o);
            }
            if (batch.empty()) {
                if (stop.load()) break;
                std::this_thread::yield();
            }
        }
    });
    for (auto& t : rec) t.join();
    stop.store(true);
    completion.join();
    const enc_state::PoolStats st = pool.stats();
    CHECK(bad.load() == 0, "%d times a state was not a new encoder's own", bad.load());
    CHECK(st.in_use == 0 && st.pooled <= 16, "after the threads: %u out, %u kept", st.in_use, st.pooled);
    CHECK(st.made + st.reused == static_cast<uint64_t>(kThreads) * kEach, "%llu + %llu blocks handed out",
          static_cast<unsigned long long>(st.made), static_cast<unsigned long long>(st.reused));
    std::printf("threads: %d encoders, %llu blocks made, %llu handed out again, %llu given back to the allocator\n", kThreads * kEach,
                static_cast<unsigned long long>(st.made), static_cast<unsigned long long>(st.reused),
                static_cast<unsigned long long>(st.freed));
}

// What it costs. A frame makes `kPerFrame` encoders on the recording side, each writes what an encoder writes at its
// start and a draw's worth of tables, and lets them go on the completion side. Before: one zeroed block of the whole
// encoder each. Now: a small zeroed object and a state from the pool, cleared when it comes back.
[[gnu::noinline]] void use_state(State* s) {
    s->draws = 1;
    std::memset(s->tables, 1, 1024);       // the arguments of a stage
    s->tables[4000] = s->tables[7000] = 1;  // and a field here and there
}
void measure() {
    using Clock = std::chrono::steady_clock;
    const int kPerFrame = 100, kFrames = 3000;
    const auto ns = [](Clock::duration d) { return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); };
    double make_old = 0, end_old = 0, make_new = 0, end_new = 0;
    std::vector<void*> blocks(kPerFrame);
    std::vector<Object*> objects(kPerFrame);
    enc_state::Pool pool(sizeof(State), 256);
    for (int round = 0; round < 2; ++round) {  // the first round warms both up
        make_old = end_old = make_new = end_new = 0;
        for (int f = 0; f < kFrames; ++f) {
            Clock::time_point t0 = Clock::now();
            for (int i = 0; i < kPerFrame; ++i) {
                void* p = std::calloc(1, kHeader + sizeof(State) + 8);
                use_state(static_cast<State*>(static_cast<void*>(static_cast<char*>(p) + kHeader)));
                blocks[static_cast<size_t>(i)] = p;
            }
            Clock::time_point t1 = Clock::now();
            for (int i = 0; i < kPerFrame; ++i) std::free(blocks[static_cast<size_t>(i)]);
            Clock::time_point t2 = Clock::now();
            make_old += ns(t1 - t0);
            end_old += ns(t2 - t1);

            t0 = Clock::now();
            for (int i = 0; i < kPerFrame; ++i) {
                State* s = new_encoder(pool, nullptr);
                use_state(s);
                objects[static_cast<size_t>(i)] = s->obj;
            }
            t1 = Clock::now();
            for (int i = 0; i < kPerFrame; ++i) {
                let_go(pool, objects[static_cast<size_t>(i)]);
                free_object(objects[static_cast<size_t>(i)]);
            }
            t2 = Clock::now();
            make_new += ns(t1 - t0);
            end_new += ns(t2 - t1);
        }
    }
    const double n = static_cast<double>(kPerFrame) * kFrames;
    std::printf("cost of an encoder, ns (made and first used on the recording side | let go on the completion side): one block "
                "%.0f | %.0f, object + state from the pool %.0f | %.0f\n",
                make_old / n, end_old / n, make_new / n, end_new / n);

    // And what a method call costs more: the state is read from the object first. Both through a pointer the compiler
    // cannot see through, as the message dispatch calls them.
    State* const s = new_encoder(pool, nullptr);
    int (*volatile direct)(State*, Sel, int) = &m_draw;
    int (*volatile by_object)(Object*, Sel, int) = kMethod<&m_draw>;
    const int kCalls = 20'000'000;
    long sum = 0;
    Clock::time_point t0 = Clock::now();
    for (int i = 0; i < kCalls; ++i) sum += direct(s, "draw:", 1);
    Clock::time_point t1 = Clock::now();
    for (int i = 0; i < kCalls; ++i) sum += by_object(s->obj, "draw:", 1);
    Clock::time_point t2 = Clock::now();
    std::printf("cost of a method call, ns: on the state itself %.2f, through the object %.2f (%ld calls)\n",
                ns(t1 - t0) / kCalls, ns(t2 - t1) / kCalls, sum);
    Object* const o = s->obj;
    let_go(pool, o);
    free_object(o);
}

}  // namespace

int main() {
    test_pool();
    test_calls();
    test_thread_without_pool();
    test_object_end();
    test_threads();
    measure();
    if (g_failed) {
        std::printf("enc_state: %d check(s) FAILED\n", g_failed);
        return 1;
    }
    std::printf("enc_state: all passed\n");
    return 0;
}
