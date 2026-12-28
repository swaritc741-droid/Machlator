// Waits that answer with an error they may not give (runtime/graphics/vulkan/patient_waits.hpp), with a driver, a clock and
// a sleep made up here.

#include <cstdio>
#include <string>
#include <vector>

#include "graphics/vulkan/patient_waits.hpp"

using namespace machlator::gfx::vk;

namespace {
int g_checks = 0, g_failed = 0;
void check(bool ok, const std::string& what) {
    ++g_checks;
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s\n", what.c_str());
}

constexpr VkResult kWrong = VK_ERROR_INITIALIZATION_FAILED;

struct Driver {
    std::vector<VkResult> answers;  // the last one again and again
    size_t asked = 0;
    int64_t clock = 1'000'000'000, slept = 0, takes = 1000;  // ns of one call
    uint64_t last_timeout = 0;
    patient_waits::State state{};

    VkResult next(uint64_t timeout) {
        last_timeout = timeout;
        clock += takes;
        const size_t i = asked < answers.size() ? asked : answers.size() - 1;
        ++asked;
        return answers[i];
    }
    VkResult wait(uint64_t timeout) {
        return patient_waits::wait(state, timeout, [this](uint64_t t) { return next(t); }, [this] { return clock; },
                                   [this](int64_t ns) {
                                       clock += ns;
                                       slept += ns;
                                   });
    }
    VkResult poll() {
        return patient_waits::poll(state, [this] { return next(0); }, [this] { return clock; });
    }
};
}  // namespace

int main() {
    for (const VkResult r : {VK_SUCCESS, VK_TIMEOUT, VK_NOT_READY, VK_ERROR_DEVICE_LOST, VK_ERROR_OUT_OF_HOST_MEMORY,
                             VK_ERROR_OUT_OF_DEVICE_MEMORY}) {
        Driver d{{r}};
        check(d.wait(100) == r && d.asked == 1 && d.slept == 0 && d.state.wrong == 0, "an answer Vulkan has goes through at once");
    }
    {
        Driver d{{kWrong, kWrong, VK_SUCCESS}};
        check(d.wait(100'000'000) == VK_SUCCESS && d.asked == 3 && d.state.wrong == 2 && d.state.since == 0, "asked again until it is right");
        check(d.last_timeout < 100'000'000 && d.last_timeout > 90'000'000, "with the time that is left");
    }
    {
        Driver d{{kWrong, VK_ERROR_DEVICE_LOST}};
        check(d.wait(UINT64_MAX) == VK_ERROR_DEVICE_LOST && d.last_timeout == UINT64_MAX, "a lost GPU stays lost, no end stays no end");
    }
    {
        Driver d{{kWrong}};
        check(d.wait(100'000'000) == VK_TIMEOUT && d.clock - 1'000'000'000 < 130'000'000, "a wait with an end keeps it");
        int slices = 1;
        while (slices < 1000 && d.wait(100'000'000) == VK_TIMEOUT) ++slices;
        check(slices > 250 && slices < 350 && d.wait(100'000'000) == kWrong, "30 s of nothing else: it is an error after all, " + std::to_string(slices));
    }
    {
        Driver d{{kWrong}};
        check(d.wait(UINT64_MAX) == kWrong && d.clock > 30'000'000'000 && d.clock < 32'000'000'000, "the same without an end");
    }
    {
        Driver d{{kWrong}};
        for (int i = 0; i < 100; ++i) d.wait(100'000'000);
        d.answers = {VK_SUCCESS};
        check(d.wait(100'000'000) == VK_SUCCESS && d.state.since == 0, "one right answer");
        d.answers = {kWrong};
        for (int i = 0; i < 250; ++i) check(d.wait(100'000'000) == VK_TIMEOUT, "and the 30 s begin anew");
    }
    {
        Driver d{{VK_TIMEOUT, VK_TIMEOUT, VK_SUCCESS}};
        check(d.wait(UINT64_MAX) == VK_SUCCESS && d.asked == 3, "a timeout of a wait without an end is no answer");
        Driver e{{VK_TIMEOUT}};
        check(e.wait(5) == VK_TIMEOUT && e.asked == 1, "of one with an end it is");
        check(e.wait(0) == VK_TIMEOUT && e.asked == 2, "a poll through a wait");
        Driver f{{kWrong}};
        check(f.wait(0) == VK_TIMEOUT && f.asked == 1 && f.slept == 0, "a poll that fails does not sleep");
    }
    {
        Driver d{{kWrong, VK_NOT_READY}};
        check(d.poll() == VK_NOT_READY && d.asked == 2 && d.slept == 0, "a fence's state asked again");
        Driver e{{kWrong}};
        check(e.poll() == VK_NOT_READY && e.asked == 3, "not known = not yet");
        e.clock += 31'000'000'000;
        check(e.poll() == kWrong, "but not for ever");
        Driver f{{VK_ERROR_DEVICE_LOST}};
        check(f.poll() == VK_ERROR_DEVICE_LOST && f.asked == 1, "a lost GPU");
    }
    std::printf("patient_waits: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
