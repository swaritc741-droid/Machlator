// The unit a GPU fault stopped at, told from the timestamps of a command buffer (metal_runtime_fault_point.hpp).
#include "../../runtime/graphics/metal/metal_runtime_fault_point.hpp"

#include <cstdio>
#include <vector>

using namespace machlator::gfx::metal;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAILED: %s\n", what);
    ++g_failed;
}
size_t point(std::vector<uint64_t> ts, std::vector<uint8_t> written, uint64_t after = 0) {
    return first_unwritten(ts.data(), written.data(), ts.size(), after, 100);
}
}  // namespace

int main() {
    check(point({}, {}) == 0, "nothing timed");
    check(point({5000, 6000, 7000}, {1, 1, 1}) == 3, "all written");
    check(point({5000, 6000, 6000, 6000}, {1, 1, 1, 1}) == 4, "units without any time of their own");
    check(point({5000, 6000, 0, 0}, {1, 1, 0, 0}) == 2, "slots never used before");
    check(point({5000, 6000, 1200, 1300}, {1, 1, 1, 1}) == 2, "slots with the times of their last use");
    check(point({5000, 1100, 1200, 1300}, {1, 1, 1, 1}) == 1, "stopped at the first unit");
    check(point({1000, 1100, 1200}, {1, 1, 1}, 4900) == 0, "the whole command buffer was skipped");
    check(point({1000, 1100, 1200}, {1, 1, 1}) == 3, "the same with nothing known of before cannot be told");
    check(point({5000, 6000, 5950, 7000}, {1, 1, 1, 1}) == 4, "a little earlier is not an old time");
    check(point({5000, 6000, 5950, 5880}, {1, 1, 1, 1}) == 3, "the latest one counts, not the one in front");
    check(point({5000, 1100, 6000}, {1, 1, 1}) == 1, "one skipped in the middle");

    {
        FaultPoints p;
        const uint8_t all[3] = {1, 1, 1};
        const uint64_t first[3] = {5000, 6000, 7000}, next[3] = {7000, 7500, 8000}, old[3] = {1000, 1100, 1200};
        check(p.look(first, all, 3, 100) == 3 && p.look(next, all, 3, 100) == 3, "one command buffer after another");
        const uint64_t cut[3] = {8100, 8200, 1200};
        check(p.look(cut, all, 3, 100) == 2 && p.reached == 8000, "cut short in the middle");
        check(p.look(old, all, 3, 100) == 0, "the next one of its submission, skipped whole");
        check(p.look(next, all, 3, 1000) == 3 && p.behind == 0, "and the GPU goes on");
        for (uint32_t i = 0; i < FaultPoints::kBehindMost; ++i) {
            const uint64_t anew[3] = {10 + i * 10, 12 + i * 10, 15 + i * 10};
            check(p.look(anew, all, 3, 100) == 0, "a clock that began anew looks old at first");
        }
        const uint64_t anew[3] = {300, 310, 320};
        check(p.look(anew, all, 3, 100) == 3 && p.reached == 320, "and is believed after a while");
        check(p.look(nullptr, nullptr, 0, 100) == 0, "nothing at all");
        p.reached = 9000;
        check(p.look(next, all, 3, 100) == 0, "behind what was reached");
        p.begin_anew();
        check(p.look(next, all, 3, 100) == 3 && p.reached == 8000, "believed at once when the clock began anew");
    }

    {
        // Two queues whose command buffers take turns: the second one's begins long before the first one's ended.
        const uint8_t all[3] = {1, 1, 1};
        const uint64_t graphics[3] = {50000, 55000, 60000}, async[3] = {51000, 54000, 59000};
        FaultPoints p;
        check(p.look(graphics, all, 3, 100, 10000) == 3 && p.look(async, all, 3, 100, 10000) == 3, "the second queue's");
        check(p.reached == 60000 && p.behind == 0, "the latest time stays");
        const uint64_t async_cut[3] = {61000, 62000, 51000}, old[3] = {20000, 21000, 22000};
        check(p.look(async_cut, all, 3, 100, 10000) == 2, "inside a command buffer a little is still too much");
        check(p.look(old, all, 3, 100, 10000) == 0, "the times of the last use lie further back than that");
        FaultPoints q;
        const uint64_t early[3] = {10, 20, 30};
        check(q.look(early, all, 3, 100, 10000) == 3 && q.look(early, all, 3, 100, 10000) == 3, "a clock younger than that");
    }

    check(may_name(500, 500, 7) && may_name(500 + kFaultNear, 500, 7), "cut short, and near the fault");
    check(!may_name(501 + kFaultNear, 500, 7), "cut short, but far from it");
    check(!may_name(499, 500, 7), "it was done before the fault was seen");
    check(may_name(500, 500, 0) && may_name(501, 500, 0), "skipped whole, right behind the fault");
    check(!may_name(502, 500, 0), "none of its units: the clock, not the place");

    constexpr int64_t s = 1'000'000'000;
    check(!watch_for_faults(500 * s, 0, 0), "no fault yet");
    check(watch_for_faults(500 * s, 495 * s, 0), "soon after a fault");
    check(!watch_for_faults(500 * s, 480 * s, 0), "long after it");
    check(!watch_for_faults(500 * s, 495 * s, kFaultsNamedMost), "enough of them named");
    std::printf("fault_point: %s\n", g_failed ? "FAILED" : "passed");
    return g_failed ? 1 : 0;
}
