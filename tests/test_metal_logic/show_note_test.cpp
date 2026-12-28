// metal_runtime_submit_note.hpp: how far the GPU came in the command buffer that shows a frame (run_metal_logic_test.py).
#include "graphics/metal/metal_runtime_submit_note.hpp"

#include <cstdio>
#include <string>

using namespace machlator::gfx::metal::submit_note;

static int g_checks = 0, g_failed = 0;
#define CHECK(x)                                              \
    do {                                                      \
        ++g_checks;                                           \
        if (!(x)) {                                           \
            ++g_failed;                                       \
            std::printf("FAILED line %d: %s\n", __LINE__, #x); \
        }                                                     \
    } while (0)

namespace {

bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

ShowNote fsr(uint32_t mark) {
    ShowNote n;
    n.by = ShowNote::kFsr1;
    n.passes = 2;
    n.sw = 640, n.sh = 360, n.dw = 1920, n.dh = 1080;
    n.mark = mark;
    return n;
}

void test_what_shows_it() {
    ShowNote n;
    CHECK(show_text(n, 0, 0, true) == "shows a frame");  // drawn straight into the screen's image, or a blit
    CHECK(show_text(fsr(0), 0, 0, true) == "shows a frame with AMD FSR 1, 640x360 -> 1920x1080");  // no markers: nothing claimed
    n = fsr(0);
    n.by = ShowNote::kSgsr1;
    CHECK(has(show_text(n, 0, 0, true), "SGSR 1"));
    n.by = ShowNote::kCopy;
    CHECK(has(show_text(n, 0, 0, true), "plain copy"));
}

// The two words in the order the GPU writes them.
void test_steps() {
    const ShowNote n = fsr(70);
    CHECK(has(show_text(n, 0, 0, true), "has not begun it: it waits for the screen"));
    CHECK(has(show_text(n, 0, 0, false), "in the work in front"));
    CHECK(has(show_text(n, 70, 0, true), "in pass 1 of 2"));
    CHECK(has(show_text(n, 70, finished_word(70, 1), true), "in pass 2 of 2"));
    CHECK(has(show_text(n, 70, finished_word(70, 2), true), "has finished its passes"));
}

// The words of the slot's last user, 64 command buffers back, are not taken for its own.
void test_old_words() {
    const ShowNote n = fsr(70);
    CHECK(has(show_text(n, 6, finished_word(6, 2), true), "has not begun it"));
    CHECK(has(show_text(n, 70, finished_word(6, 2), true), "in pass 1 of 2"));
}

// A mark's low 24 bits are what the second word keeps: they are never 0, which is what fresh memory holds.
void test_numbers() {
    CHECK(next_mark(0) == 1);
    CHECK(next_mark(0xfffffe) == 0xffffff);
    CHECK(next_mark(0xffffff) == 0x1000001);
    CHECK(next_mark(0xffffffff) == 1);
    const ShowNote n = fsr(0x1000001);
    CHECK(has(show_text(n, 0x1000001, finished_word(0x1000001, 1), true), "in pass 2 of 2"));
    CHECK(has(show_text(n, 0, 0, true), "has not begun it"));
}

}  // namespace

int main() {
    test_what_shows_it();
    test_steps();
    test_old_words();
    test_numbers();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
