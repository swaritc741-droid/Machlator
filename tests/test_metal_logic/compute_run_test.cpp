// metal_runtime_compute_run.hpp: which barrier a dispatch needs, checked against a model of who sees whose writes.
#include <cstdio>
#include <random>

#include "graphics/metal/metal_runtime_compute_run.hpp"

using namespace machlator::gfx::metal::compute_run;

namespace {

int g_failed = 0;
void check(bool ok, const char* what, int line) {
    if (ok) return;
    ++g_failed;
    std::printf("FAIL line %d: %s\n", line, what);
}
#define CHECK(c) check((c), #c, __LINE__)

enum { kCompute = 1, kIndirect = 2, kOther = 4 };  // who reads
enum { kByDispatch = 0, kByOther = 1 };            // who wrote: a dispatch; a draw or a copy

// The GPU: for each kind of writer, whether its last write has been made available, and to whom it is visible. A barrier makes
// the writes of its sources available, and what is available visible to its readers if it was visible to one of its sources
// (a chain) or written by them.
struct Gpu {
    int seen[2] = {7, 7};
    int barriers = 0, wide = 0;
    void write(int who) { seen[who] = 0; }
    void barrier(bool from_dispatch, bool from_other, int to) {
        ++barriers;
        wide += from_other ? 1 : 0;
        if (from_dispatch || (from_other && seen[kByDispatch] == 7)) seen[kByDispatch] |= to;
        if (from_other || (seen[kByOther] & kCompute)) seen[kByOther] |= to;
    }
};

// The runtime's side: a command buffer and its compute encoders, with the end of an encoder owing its barrier or not.
struct Recorder {
    Gpu gpu;
    bool owing = true;
    bool pending = false, owes = false;
    bool concurrent = false, due = true, ready = false;
    int fresh = 0;  // dispatches of the encoder since its last barrier

    void take() {  // CmdHandle's conversion
        if (!owes) return;
        owes = false;
        gpu.barrier(true, false, 7);
    }
    void flush() {
        if (owes) {
            owes = false;
            pending = true;
        }
        if (!pending) return;
        pending = false;
        gpu.barrier(true, false, 7);
    }
    void begin(bool conc) {
        concurrent = conc;
        due = true;
        ready = false;
        fresh = 0;
    }
    void game_barrier() { due = true; }
    Before dispatch(bool indirect) {
        const bool went_on = owes;
        owes = false;
        if (went_on) pending = true;
        const Before b = before({pending, went_on, concurrent, due, indirect, ready});
        const int need = kCompute | (indirect ? kIndirect : 0);
        if (b == Before::kNothing) {
            // Only what the dispatches of this encoder since its last barrier wrote may be unseen.
            CHECK(concurrent && fresh > 0);
            CHECK((gpu.seen[kByOther] & need) == need);
        } else {
            due = false;
            ready = indirect;
            fresh = 0;
            gpu.barrier(true, b == Before::kAll, need);
            CHECK((gpu.seen[kByDispatch] & need) == need);
            CHECK((gpu.seen[kByOther] & need) == need);
        }
        gpu.write(kByDispatch);
        ++fresh;
        pending = true;
        return b;
    }
    void end() {
        if (owes) return;
        if (owing && pending) {
            pending = false;
            owes = true;
        } else {
            flush();
        }
    }
    // A draw, a copy: reads anything, writes. The ends of render passes and runs of copies make their writes visible to all
    // but the dispatches (these ask for it themselves).
    void other() {
        take();
        CHECK(!pending);
        CHECK(gpu.seen[kByDispatch] == 7);
        gpu.write(kByOther);
        gpu.seen[kByOther] = kIndirect | kOther;
    }
};

}  // namespace

int main() {
    {   // Two encoders one behind the other: one narrow barrier between them.
        for (const bool owing : {false, true}) {
            Recorder r;
            r.owing = owing;
            r.other();
            r.begin(false);
            CHECK(r.dispatch(false) == Before::kAll);
            r.end();
            const int at = r.gpu.barriers, wide = r.gpu.wide;
            r.begin(false);
            CHECK(r.dispatch(false) == (owing ? Before::kDispatches : Before::kAll));
            r.end();
            r.other();
            if (owing) CHECK(r.gpu.barriers == at + 2 && r.gpu.wide == wide);  // between them, and before the draw
        }
    }
    {   // A concurrent encoder behind another one still waits for it, once.
        Recorder r;
        r.begin(true);
        CHECK(r.dispatch(false) == Before::kAll);
        CHECK(r.dispatch(false) == Before::kNothing);
        r.end();
        r.begin(true);
        CHECK(r.dispatch(false) == Before::kDispatches);
        CHECK(r.dispatch(false) == Before::kNothing);
        CHECK(r.dispatch(true) == Before::kDispatches);  // arguments: that barrier did not hold for them
        CHECK(r.dispatch(true) == Before::kNothing);
        r.game_barrier();
        CHECK(r.dispatch(false) == Before::kDispatches);
    }
    {   // The arguments of its first dispatch may be older than the encoder before.
        Recorder r;
        r.other();
        r.begin(false);
        r.dispatch(false);
        r.end();
        r.begin(false);
        CHECK(r.dispatch(true) == Before::kAll);
        r.end();
        r.begin(false);  // an encoder without a dispatch changes nothing
        r.end();
        r.begin(false);
        CHECK(r.dispatch(false) == Before::kDispatches);
    }
    std::mt19937 rng(7);
    const auto chance = [&](unsigned percent) { return rng() % 100 < percent; };
    int fewer = 0;
    for (int round = 0; round < 4000; ++round) {
        Recorder with, without;
        without.owing = false;
        const unsigned mix = rng() % 100;
        for (int i = 0; i < 40; ++i) {
            if (chance(mix)) {
                with.other();
                without.other();
                continue;
            }
            const bool conc = chance(50);
            with.begin(conc);
            without.begin(conc);
            for (unsigned k = rng() % 5; k > 0; --k) {
                if (chance(20)) {
                    with.game_barrier();
                    without.game_barrier();
                }
                const bool indirect = chance(30);
                with.dispatch(indirect);
                without.dispatch(indirect);
            }
            if (chance(90)) {
                with.end();
                without.end();
            } else {  // never ended: the next encoder's start flushes, as cb_render_encoder does
                with.flush();
                without.flush();
            }
        }
        CHECK(with.gpu.barriers <= without.gpu.barriers && with.gpu.wide <= without.gpu.wide);
        fewer += with.gpu.barriers < without.gpu.barriers;
        if (g_failed > 5) break;
    }
    CHECK(fewer > 3000);
    std::printf(g_failed ? "compute runs: %d FAILED\n" : "compute runs: passed\n", g_failed);
    return g_failed ? 1 : 0;
}
