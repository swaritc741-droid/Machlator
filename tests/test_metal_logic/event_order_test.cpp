// The order in which command buffers of several MTLCommandQueues reach one Vulkan queue (metal_runtime_event_order.hpp), on a
// PC. Built and run by run_metal_logic_test.py.

#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_event_order.hpp"

using namespace machlator::gfx::metal;

static int g_failed = 0;
#define CHECK(x) \
    do { \
        if (!(x)) { \
            std::printf("FAILED %s:%d  %s\n", __FILE__, __LINE__, #x); \
            ++g_failed; \
        } \
    } while (0)

// A command buffer as the game encodes it: work, signals and waits in a row. Cut into chunks the way the runtime does.
struct Encoder {
    EventOrder& order;
    std::string name;
    std::vector<std::string> chunks{""};
    std::vector<EventUse> uses;
    bool always_cut = true;  // false: only behind a signal (EventOrder::cut_needed)
    Encoder(EventOrder& o, std::string n, bool cut = true) : order(o), name(std::move(n)), always_cut(cut) {}
    Encoder& work(char c) {
        chunks.back() += c;
        return *this;
    }
    Encoder& signal(EventValue& e, uint64_t v) {
        uses.push_back({&e, v, static_cast<uint32_t>(chunks.size() - 1), false});
        return *this;
    }
    Encoder& wait(EventValue& e, uint64_t v) {
        if (!EventOrder::wait_needed(uses, &e, v)) return *this;
        const bool cut = always_cut || EventOrder::cut_needed(uses, static_cast<uint32_t>(chunks.size() - 1));
        if (!chunks.back().empty() && cut) chunks.push_back("");
        uses.push_back({&e, v, static_cast<uint32_t>(chunks.size() - 1), true});
        return *this;
    }
};

struct Gpu {
    std::string ran;  // the work in the order it got into the queue
    std::vector<std::string> steps;
    bool join = false;  // first parts go with the submission of what comes right behind them (mtl_events::pump)
    std::string taken;  // ... those that stand there
    size_t submits = 0;
    void submit(const std::string& more = "") {
        ran += taken + more;
        taken.clear();
        ++submits;
    }
    void pump(EventOrder& o, int64_t now = 0) {
        bool any = false;
        for (;;) {
            const EventOrder::Step s = o.next();
            if (!s.b && !any) return;
            if (any && (!s.b || (s.last && s.b->presents))) {
                submit();
                any = false;
                o.settle();
                if (!s.b) continue;
            }
            auto* e = static_cast<Encoder*>(s.b->cb);
            std::string part;
            for (uint32_t c = s.from; c < s.to; ++c) part += e->chunks[c];
            steps.push_back(e->name + ":" + part + (s.last ? "." : ""));
            any = join && !s.last;
            if (any) {
                taken += part;
            } else {
                submit(part);
            }
            o.done(s, now, nullptr, !any);
        }
    }
    void commit(EventOrder& o, Encoder& e, const void* queue, int64_t now = 0, bool after_all = false, bool presents = false) {
        EventOrder::Buffer b;
        b.cb = &e;
        b.queue = queue;
        b.chunks = static_cast<uint32_t>(e.chunks.size());
        b.uses = e.uses;
        b.after_all = after_all;
        b.since = now;
        b.presents = presents;
        o.add(std::move(b));
        pump(o, now);
    }
};

static const char kQueues[2] = {};
static const void* const G = &kQueues[0];
static const void* const C = &kQueues[1];

static bool before(const std::string& s, char a, char b) {
    return s.find(a) != std::string::npos && s.find(b) != std::string::npos && s.find(a) < s.find(b);
}

int main() {
    {  // One queue: nothing is cut or held, the order of -commit is the order of the GPU.
        EventOrder o;
        EventValue e;
        Gpu g;
        Encoder a(o, "a"), b(o, "b");
        a.work('1').signal(e, 1);
        g.commit(o, a, G);
        b.wait(e, 1).work('2');
        CHECK(b.uses.empty() && b.chunks.size() == 1);  // the signal is submitted: no wait is noted
        g.commit(o, b, G);
        CHECK(g.ran == "12" && o.empty());
    }
    {  // One queue, encoded ahead of the commits: the wait cuts, but nothing waits longer than the commit before it.
        EventOrder o;
        EventValue e;
        Gpu g;
        Encoder a(o, "a"), b(o, "b");
        a.work('1').signal(e, 1);
        b.work('2').wait(e, 1).work('3');
        CHECK(b.chunks.size() == 2);
        g.commit(o, a, G);
        g.commit(o, b, G);
        CHECK(g.ran == "123" && o.empty() && g.steps.size() == 2);  // both chunks in one step
    }
    {  // The buffer's own signal meets its own wait.
        EventOrder o;
        EventValue e;
        Gpu g;
        Encoder a(o, "a");
        a.work('1').signal(e, 7).wait(e, 7).work('2');
        CHECK(a.chunks.size() == 1 && a.uses.size() == 1);
        g.commit(o, a, G);
        CHECK(g.ran == "12" && e.submitted == 7);
    }
    // A pass whose mesh draws are compute work (mesh_fallback): 'c' fills the arena all command buffers share, 'p' draws from it. A
    // wait behind the pass that cuts nothing holds the chunk of the pass back; noted at the chunk before it (first_chunk), it holds
    // both, and what another queue does there in the meantime cannot come between them.
    for (const uint32_t noted : {2u, 1u}) {
        EventOrder o;
        EventValue e;
        Gpu g;
        Encoder a(o, "a"), b(o, "b");
        a.chunks = {"x", "c", "p"};
        a.uses.push_back({&e, 1, noted, true});
        b.chunks = {"y", "C", "P"};
        b.uses.push_back({&e, 1, 2, false});
        g.commit(o, a, G);
        g.commit(o, b, C);
        CHECK(g.ran == (noted == 2 ? "xcyCPp" : "xyCPcp") && o.empty());
    }
    {  // The frame of Assassin's Creed Shadows: the compute buffer is committed last and depends on the depth pass, the
       // graphics buffers depend on its bones and its ambient occlusion.
        EventOrder o;
        EventValue ev_bones, ev_depth, ev_ao;
        Gpu g;
        Encoder depth(o, "depth"), light(o, "light"), show(o, "show"), async(o, "async");
        depth.wait(ev_bones, 1).work('D').signal(ev_depth, 1);
        light.work('S').wait(ev_ao, 1).work('L');
        show.work('P');
        async.work('B').signal(ev_bones, 1).wait(ev_depth, 1).work('A').signal(ev_ao, 1);
        g.commit(o, depth, G);
        g.commit(o, light, G);
        g.commit(o, show, G, 0, false, true);
        CHECK(g.ran.empty() && o.size() == 3 && o.first_present() && o.first_present()->cb == &show);
        g.commit(o, async, C);
        CHECK(g.ran == "BDSALP");
        CHECK(o.empty());
    }
    {  // The same frame with the first parts joined: the order stays, B goes with D, S with A, and the present alone.
        EventOrder o;
        EventValue ev_bones, ev_depth, ev_ao;
        Gpu g;
        g.join = true;
        Encoder depth(o, "depth"), light(o, "light"), show(o, "show"), async(o, "async");
        depth.wait(ev_bones, 1).work('D').signal(ev_depth, 1);
        light.work('S').wait(ev_ao, 1).work('L');
        show.work('P');
        async.work('B').signal(ev_bones, 1).wait(ev_depth, 1).work('A').signal(ev_ao, 1);
        g.commit(o, depth, G);
        g.commit(o, light, G);
        g.commit(o, show, G, 0, false, true);
        g.commit(o, async, C);
        CHECK(g.ran == "BDSALP" && g.submits == 4 && o.empty() && ev_bones.submitted == 1 && ev_depth.submitted == 1);
    }
    {  // The same frame, cut only behind signals: S waits together with L, nothing depends on it.
        EventOrder o;
        EventValue ev_bones, ev_depth, ev_ao;
        Gpu g;
        g.join = true;
        Encoder depth(o, "depth", false), light(o, "light", false), show(o, "show", false), async(o, "async", false);
        depth.wait(ev_bones, 1).work('D').signal(ev_depth, 1);
        light.work('S').wait(ev_ao, 1).work('L');
        show.work('P');
        async.work('B').signal(ev_bones, 1).wait(ev_depth, 1).work('A').signal(ev_ao, 1);
        CHECK(light.chunks.size() == 1 && async.chunks.size() == 2);
        g.commit(o, depth, G);
        g.commit(o, light, G);
        CHECK(g.ran.empty());
        g.commit(o, show, G, 0, false, true);
        g.commit(o, async, C);
        CHECK(g.ran == "BDASLP" && o.empty());
    }
    {  // What is taken counts for the order's own next steps, and for nobody else before it is in the queue.
        EventOrder o;
        EventValue e, never;
        Gpu g;
        Encoder a(o, "a"), b(o, "b"), c(o, "c");
        a.work('1').signal(e, 1).wait(never, 1).work('2');
        b.wait(e, 1).work('3');
        const auto put = [&o](Encoder& x, const void* q) {
            EventOrder::Buffer buf;
            buf.cb = &x;
            buf.queue = q;
            buf.chunks = static_cast<uint32_t>(x.chunks.size());
            buf.uses = x.uses;
            o.add(std::move(buf));
        };
        put(a, G);
        put(b, C);
        const EventOrder::Step s = o.next();
        CHECK(s.b && s.b->cb == &a && s.from == 0 && s.to == 1 && !s.last);
        o.done(s, 0, nullptr, false);
        CHECK(e.submitted == 0 && EventOrder::wait_needed({}, &e, 1));
        const EventOrder::Step t = o.next();
        CHECK(t.b && t.b->cb == &b && t.last);
        o.settle();
        CHECK(e.submitted == 1 && !EventOrder::wait_needed({}, &e, 1));
        o.done(t, 0);
        CHECK(!o.next().b && o.size() == 1);
    }
    {  // A buffer without events stays behind a held one of its queue; the other queue goes on.
        EventOrder o;
        EventValue e;
        Gpu g;
        Encoder a(o, "a"), b(o, "b"), c(o, "c"), d(o, "d");
        a.work('1').wait(e, 1).work('2');
        b.work('3');
        c.work('4');
        d.signal(e, 1);
        g.commit(o, a, G);
        CHECK(g.ran == "1" && o.blocks(G, false) && !o.blocks(C, false) && o.blocks(C, true));
        g.commit(o, b, G);
        g.commit(o, c, C);
        CHECK(g.ran == "14" && o.size() == 2);
        g.commit(o, d, C);
        CHECK(g.ran == "1423" && o.empty());
    }
    {  // The present worker's buffer goes after everything committed before it, and holds nobody up.
        EventOrder o;
        EventValue e;
        Gpu g;
        const int worker = 0;
        Encoder a(o, "a"), p(o, "p"), c(o, "c"), d(o, "d");
        a.wait(e, 1).work('1');
        p.work('P');
        c.work('C');
        d.signal(e, 1);
        g.commit(o, a, G);
        g.commit(o, p, &worker, 0, true);
        g.commit(o, c, C);
        CHECK(g.ran == "C");
        g.commit(o, d, C);
        CHECK(g.ran == "C1P" && o.empty());
    }
    {  // Values only grow; a later value meets an earlier wait.
        EventOrder o;
        EventValue e;
        Gpu g;
        Encoder a(o, "a"), b(o, "b"), c(o, "c");
        a.wait(e, 3).work('1');
        b.work('2').signal(e, 5);
        c.work('3').signal(e, 4);
        g.commit(o, a, G);
        g.commit(o, b, C);
        g.commit(o, c, C);
        CHECK(g.ran == "213" && e.submitted == 5);
    }
    {  // Never signalled: the one that waits for it is named, not the ones behind or those that wait for that one.
        EventOrder o;
        EventValue never, e;
        Gpu g;
        Encoder a(o, "a"), b(o, "b"), c(o, "c");
        a.wait(e, 1).work('1');
        b.wait(never, 9).work('2').signal(e, 1);
        c.work('3');
        g.commit(o, a, G, 100);
        g.commit(o, b, C, 200);
        g.commit(o, c, C, 300);
        CHECK(g.ran.empty());
        EventOrder::Buffer* bad = o.culprit();
        CHECK(bad && bad->cb == &b && o.unmet(*bad) && o.unmet(*bad)->event == &never && bad->since == 200);
        o.force(bad);
        CHECK(!o.culprit());  // it can move now
        g.pump(o, 5000);
        CHECK(g.ran == "213" && o.empty());  // a's own wait was still kept
    }
    {  // The clock of a buffer starts when it becomes the first of its queue.
        EventOrder o;
        EventValue e, f;
        Gpu g;
        Encoder a(o, "a"), b(o, "b"), c(o, "c");
        a.wait(e, 1).work('1');
        b.wait(f, 1).work('2');
        c.signal(e, 1);
        g.commit(o, a, G, 10);
        g.commit(o, b, G, 20);
        g.commit(o, c, C, 900);
        CHECK(g.ran == "1" && o.size() == 1 && o.find(&b)->since == 900 && o.culprit() == o.find(&b));
    }
    {  // A circle (a Mac would stand still for good): somebody is named, and everything gets out.
        EventOrder o;
        EventValue e, f;
        Gpu g;
        Encoder a(o, "a"), b(o, "b");
        a.wait(e, 1).work('1').signal(f, 1);
        b.wait(f, 1).work('2').signal(e, 1);
        g.commit(o, a, G);
        g.commit(o, b, C);
        CHECK(g.ran.empty() && o.culprit());
        o.force(o.culprit());
        g.pump(o);
        CHECK(o.empty() && g.ran.size() == 2);
    }
    {  // A buffer that waits for one behind it in its own queue.
        EventOrder o;
        EventValue e;
        Gpu g;
        Encoder a(o, "a"), b(o, "b");
        a.wait(e, 1).work('1');
        b.work('2').signal(e, 1);
        g.commit(o, a, G);
        g.commit(o, b, G);
        CHECK(g.ran.empty() && o.culprit() && o.culprit()->cb == &a);
        o.force(o.find(&b));  // the game waits for b: a has to go too
        g.pump(o);
        CHECK(g.ran == "12" && o.empty());
    }
    {  // Given up: as before, in the order of -commit.
        EventOrder o;
        EventValue e;
        Gpu g;
        Encoder a(o, "a"), b(o, "b");
        a.work('1').wait(e, 1).work('2');
        b.work('3').signal(e, 1);
        o.give_up();
        g.commit(o, a, G);
        g.commit(o, b, C);
        CHECK(g.ran == "123" && o.gave_up());
    }
    {  // Many frames of three queues that commit in any order: every wait is met by work submitted before it, every queue
       // keeps its order, nothing is left. The game's own order (`true_order`) has no circle by construction.
        std::mt19937 rng(20261223);
        size_t submits[2] = {}, parts[2] = {};
        for (int round = 0; round < 800; ++round) {
            EventOrder o;
            Gpu g;
            g.join = round % 2 != 0;
            constexpr int kQ = 3, kPieces = 24;
            const int queues[kQ] = {};
            std::vector<std::unique_ptr<EventValue>> events;
            std::vector<std::vector<std::unique_ptr<Encoder>>> buf(kQ);
            std::vector<std::pair<char, char>> need;  // first before second
            struct Piece {
                int q;
                char c;
                EventValue* e;
            };
            std::vector<Piece> pieces;
            const bool cut = round % 4 < 2;  // else only behind signals
            for (int q = 0; q < kQ; ++q) buf[q].push_back(std::make_unique<Encoder>(o, "q", cut));
            // In the order things must happen: each piece may wait for pieces of other queues made before it.
            for (int i = 0; i < kPieces; ++i) {
                const int q = static_cast<int>(rng() % kQ);
                if (rng() % 4 == 0) buf[q].push_back(std::make_unique<Encoder>(o, "q", cut));
                Encoder& e = *buf[q].back();
                const char c = static_cast<char>('A' + i);
                for (const Piece& p : pieces) {
                    if (p.e && p.q != q && rng() % 5 == 0) {
                        e.wait(*p.e, 1);
                        need.push_back({p.c, c});
                    }
                }
                e.work(c);
                if (rng() % 3 == 0) {  // nobody is told of it
                    pieces.push_back({q, c, nullptr});
                    continue;
                }
                events.push_back(std::make_unique<EventValue>());
                e.signal(*events.back(), 1);
                pieces.push_back({q, c, events.back().get()});
            }
            for (const auto& of_queue : buf) {
                for (const auto& e : of_queue) parts[round % 4 >= 2] += e->chunks.size();
            }
            std::vector<size_t> at(kQ, 0);
            for (;;) {
                std::vector<int> open;
                for (int q = 0; q < kQ; ++q) {
                    if (at[q] < buf[q].size()) open.push_back(q);
                }
                if (open.empty()) break;
                const int q = open[rng() % open.size()];
                g.commit(o, *buf[q][at[q]++], &queues[q]);
            }
            CHECK(o.empty() && g.ran.size() == kPieces && g.taken.empty());
            for (const auto& e : events) CHECK(e->submitted == 1);
            submits[g.join] += g.submits;
            for (const auto& [a, b] : need) CHECK(before(g.ran, a, b));
            for (size_t i = 0; i < pieces.size(); ++i) {
                for (size_t k = i + 1; k < pieces.size(); ++k) {
                    if (pieces[i].q == pieces[k].q) CHECK(before(g.ran, pieces[i].c, pieces[k].c));
                }
            }
        }
        CHECK(submits[1] < submits[0] && parts[1] < parts[0]);
    }
    std::printf(g_failed ? "%d FAILED\n" : "event_order: ok\n", g_failed);
    return g_failed ? 1 : 0;
}
