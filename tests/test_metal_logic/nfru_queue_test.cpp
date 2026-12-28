// PC test of graphics/nfru/nfru_queue.hpp: the GPU is a thread that takes command buffers in their order, sets the first event
// of a pair and waits for the second.
#include "graphics/nfru/nfru_queue.hpp"

#include <cstdio>
#include <vector>

using machlator::gfx::nfru::JobQueue;
using namespace std::chrono_literals;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++g_failed;
}

struct Fake {
    std::atomic<int> first[JobQueue::kPairs]{}, second[JobQueue::kPairs]{};
    std::atomic<int> runs{0}, awake{0}, rests{0};
    std::atomic<bool> refuse{false}, lost{false};
    std::atomic<int> input[2]{}, answer[2]{};
    JobQueue::Hooks hooks() {
        JobQueue::Hooks h;
        h.begin = [] {};
        h.reset = [this](uint32_t p) { first[p] = 0; second[p] = 0; };
        h.reached = [this](uint32_t p) { return lost ? -1 : first[p].load(); };
        h.run = [this](uint32_t slot, double* ms) {
            if (refuse) return false;
            std::this_thread::sleep_for(500us);
            answer[slot] = input[slot] + 1000;
            ++runs;
            *ms = 0.5;
            return true;
        };
        h.let_go = [this](uint32_t p) { second[p] = 1; };
        h.awake = [this](bool on) { ++(on ? awake : rests); };
        return h;
    }
    // The GPU's part of one command buffer; false: it stood still for 3 s.
    bool gpu(const JobQueue::Job& j, int picture, int* got) {
        input[j.slot] = picture;
        first[j.pair] = 1;
        const auto until = std::chrono::steady_clock::now() + 3s;
        while (!second[j.pair]) {
            if (std::chrono::steady_clock::now() > until) return false;
            std::this_thread::sleep_for(20us);
        }
        *got = answer[j.slot];
        return true;
    }
};
}  // namespace

int main() {
    {
        Fake f;
        JobQueue q(f.hooks());
        // Three frames recorded ahead of the GPU, as in a game.
        std::deque<std::pair<JobQueue::Job, int>> sent;
        bool stood = false, right = true;
        int n = 0;
        for (; n < 200; ++n) {
            JobQueue::Job j;
            if (!q.push(&j)) { stood = true; break; }
            sent.push_back({j, n});
            if (sent.size() < 3) continue;
            int got = 0;
            if (!f.gpu(sent.front().first, sent.front().second, &got)) { stood = true; break; }
            right = right && got == sent.front().second + 1000;
            sent.pop_front();
        }
        for (auto& s : sent) {
            int got = 0;
            stood = stood || !f.gpu(s.first, s.second, &got);
            right = right && got == s.second + 1000;
        }
        check(!stood && n == 200, "200 frames, three ahead of the GPU: it never stands still");
        check(right, "every frame gets its own answer");
        std::this_thread::sleep_for(20ms);
        const JobQueue::Stats s = q.stats();
        check(s.runs == 200 && s.failed == 0 && s.lost == 0 && s.run_ms > 0.4, "the numbers are right");
        check(f.awake == 1 && f.rests == 0, "the NPU is kept awake the whole time");
        std::this_thread::sleep_for(700ms);
        check(f.rests == 1, "and let go when no frame comes");
    }
    {
        Fake f;
        JobQueue q(f.hooks());
        JobQueue::Job never, next;
        q.push(&never);
        q.push(&next);
        const auto t0 = std::chrono::steady_clock::now();
        int got = 0;
        const bool ok = f.gpu(next, 7, &got);
        check(ok && got == 1007 && std::chrono::steady_clock::now() - t0 < 500ms,
              "a command buffer that was never sent does not hold the next one");
        check(q.stats().lost == 1, "and is counted");
    }
    {
        Fake f;
        f.refuse = true;
        JobQueue q(f.hooks());
        bool ok = true;
        for (int i = 0; i < 3; ++i) {
            JobQueue::Job j;
            int got = 0;
            ok = ok && q.push(&j) && f.gpu(j, i, &got);
        }
        std::this_thread::sleep_for(20ms);
        check(ok && q.stats().failed_in_a_row == 3, "a network that fails lets the GPU go on");
    }
    {
        Fake f;
        JobQueue q(f.hooks());
        JobQueue::Job j;
        int n = 0;
        while (n < 100 && q.push(&j)) ++n;
        check(n > 4 && n < static_cast<int>(JobQueue::kPairs), "a pair is not handed out while it may be in use");
    }
    {
        Fake f;
        std::vector<JobQueue::Job> all(5);
        {
            JobQueue q(f.hooks());
            for (auto& j : all) q.push(&j);
        }
        bool every = true;
        for (auto& j : all) every = every && f.second[j.pair] == 1;
        check(every, "the end of the thread lets everything go");
    }
    {
        Fake f;
        f.lost = true;
        JobQueue q(f.hooks());
        JobQueue::Job j;
        q.push(&j);
        std::this_thread::sleep_for(100ms);
        check(f.second[j.pair] == 1 && q.stats().lost == 1, "a lost device is not waited for");
    }
    std::printf(g_failed ? "%d FAILED\n" : "all right\n", g_failed);
    return g_failed ? 1 : 0;
}