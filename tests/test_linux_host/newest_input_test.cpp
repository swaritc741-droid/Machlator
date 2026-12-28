#include <cstdio>

#include "newest_input.hpp"

using machlator::frameworks::NewestInput;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s\n", what);
}
}  // namespace

int main() {
    {
        NewestInput n;
        check(!n.pointer(), "nothing used yet leaves the controller available");
        n.pointer_moved(20, 0);
        check(n.pointer(), "a pointer that moves is the newest");
        n.pad(false);
        check(n.pointer(), "a controller at rest changes nothing");
        n.pad(true);
        check(!n.pointer(), "a controller in use is the newest");
        n.pad(false);
        check(!n.pointer(), "letting go of the controller keeps it the newest");
        n.pointer_pressed();
        check(n.pointer(), "a click is enough");
    }
    {
        NewestInput n;
        n.pad(true);
        n.pointer_moved(500, 500);
        n.pointer_pressed();
        check(!n.pointer(), "the pointer does not take over while the controller is held");
        n.pad(false);
        n.pointer_moved(3, 0);
        check(!n.pointer(), "a small shake is not a movement");
        n.pointer_moved(-3, 0);
        n.pointer_moved(0, 3);
        check(n.pointer(), "slow movement adds up");
    }
    {
        NewestInput n;
        n.pointer_moved(5, 0);
        n.pad(true);
        n.pad(false);
        n.pointer_moved(5, 0);
        check(!n.pointer(), "the distance starts again after the controller was used");
    }
    std::printf("%d failed\n", g_failed);
    return g_failed != 0;
}
