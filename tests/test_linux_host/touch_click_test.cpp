#include <cstdio>
#include <string>

#include "touch_click.hpp"

using machlator::linux_host::TouchClick;
using std::chrono::milliseconds;

static int failures = 0;

struct Run {
    std::string log;
    TouchClick::Time start{};
    TouchClick touch{[this](float x, float) { log += "m" + std::to_string(static_cast<int>(x * 100 + 0.5f)) + " "; },
                     [this](bool down) { log += down ? "D " : "U "; }};
    TouchClick::Time at(int ms) const { return start + milliseconds(ms); }
    void expect(const char* name, const char* wanted) {
        if (log == wanted) return;
        std::printf("%s: '%s' instead of '%s'\n", name, log.c_str(), wanted);
        ++failures;
    }
};

int main() {
    {
        Run r;
        r.touch.down(1, 0.5f, 0.5f, r.at(0));
        r.touch.tick(r.at(79));
        r.expect("the pointer arrives first", "m50 ");
        r.touch.tick(r.at(80));
        r.expect("the press follows", "m50 D ");
        r.touch.move(1, 0.6f, 0.5f);
        r.touch.up(1, 0.7f, 0.5f);
        r.expect("the lift releases", "m50 D m60 m70 U ");
        if (r.touch.waiting()) ++failures;
    }
    {
        Run r;
        r.touch.down(1, 0.5f, 0.5f, r.at(0));
        r.touch.up(1, 0.5f, 0.5f);
        r.touch.tick(r.at(40));
        r.expect("a quick tap still waits", "m50 ");
        r.touch.tick(r.at(80));
        r.touch.tick(r.at(119));
        r.expect("a quick tap is held", "m50 D ");
        r.touch.tick(r.at(120));
        r.expect("a quick tap clicks once", "m50 D U ");
    }
    {
        Run r;
        r.touch.down(1, 0.5f, 0.5f, r.at(0));
        r.touch.move(1, 0.51f, 0.5f);
        r.expect("a finger that settles does not press", "m50 ");
        r.touch.move(1, 0.6f, 0.5f);
        r.expect("a drag starts where it touched", "m50 D m60 ");
    }
    {
        Run r;
        r.touch.down(1, 0.5f, 0.5f, r.at(0));
        r.touch.down(2, 0.1f, 0.5f, r.at(10));
        r.touch.up(2, 0.1f, 0.5f);
        r.touch.tick(r.at(80));
        r.touch.up(1, 0.5f, 0.5f);
        r.expect("other fingers are ignored", "m50 D m50 U ");
    }
    {
        Run r;
        r.touch.down(1, 0.5f, 0.5f, r.at(0));
        r.touch.up(1, 0.5f, 0.5f);
        r.touch.down(2, 0.2f, 0.5f, r.at(50));
        r.touch.tick(r.at(130));
        r.expect("a second tap completes the first", "m50 D U m20 D ");
    }
    std::printf("%s\n", failures ? "FAILED" : "OK");
    return failures != 0;
}
