// Which functions of a source are compiled when its library is made (runtime/graphics/metal/metal_runtime_msl_entries.hpp).
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "graphics/metal/metal_runtime_msl_entries.hpp"

using machlator::gfx::metal::msl::EntryHabit;
using Names = std::vector<std::string>;
using Now = std::vector<bool>;

static void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAILED: %s\n", what);
    std::exit(1);
}

int main() {
    const Names vs{"main0", "main0_z", "main0_wl"};
    {
        EntryHabit h;
        check(h.now(vs) == Now({true, true, true}), "nothing known: all of them, as Metal does");
        check(h.now({"only"}) == Now({true}) && h.now({}).empty(), "one function, none");
        for (uint32_t i = 0; i + 1 < EntryHabit::kEnough; ++i) {
            uint64_t lib = 0;
            h.take(vs, 1, lib);
        }
        check(h.now(vs) == Now({true, true, true}), "too few libraries to tell");
        uint64_t lib = 0;
        h.take(vs, 1, lib);
        check(h.now(vs) == Now({false, true, false}), "only the one the program takes");
        check(h.now({"main0", "main0_wl"}) == Now({true, false}), "none of them is ever taken: still one is compiled");
        check(h.now({"main0", "new"}) == Now({false, true}), "a name not met before is compiled");
        for (int i = 0; i < 100; ++i) h.take(vs, 1, lib);
        for (int i = 0; i < 6; ++i) {
            uint64_t l = 0;
            h.take(vs, 1, l);
            h.take(vs, 2, l);
            check(l == 6, "the library's note");
        }
        check(h.now(vs) == Now({false, true, true}), "6 of 22 is more than one in four; one library counts once");
    }
    {
        EntryHabit h;  // a program that takes them all
        for (int i = 0; i < 40; ++i) {
            uint64_t l = 0;
            for (size_t k = 0; k < vs.size(); ++k) h.take(vs, k, l);
        }
        check(h.now(vs) == Now({true, true, true}), "all taken: all compiled");
        uint64_t l = 0;
        h.take(vs, 3, l);
        check(l == 0, "no such function");
        const Names many(70, "x");
        h.take(many, 69, l);
        check(l == 0 && h.now(many).size() == 70, "more functions than a note holds");
    }
    {
        EntryHabit h;  // several threads
        std::vector<std::thread> ts;
        for (int t = 0; t < 4; ++t) {
            ts.emplace_back([&] {
                for (int i = 0; i < 500; ++i) {
                    uint64_t l = 0;
                    h.take(vs, 0, l);
                    (void)h.now(vs);
                }
            });
        }
        for (auto& t : ts) t.join();
        check(h.now(vs) == Now({true, false, false}), "from several threads");
    }
    std::printf("ok\n");
}
