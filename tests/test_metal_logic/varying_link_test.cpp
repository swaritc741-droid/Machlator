// runtime/graphics/metal/varying_link.hpp: a vertex function's outputs go where the fragment function reads them, by name.
#include "graphics/metal/varying_link.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace machlator::gfx::metal;

namespace {
int g_failed = 0, g_checks = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (ok) return;
    std::printf("FAIL %s\n", what);
    ++g_failed;
}

struct Stage {
    uint32_t mask = 0;
    uint32_t tags[32] = {};
    std::map<std::string, uint32_t> at;
    void put(const std::string& name, uint32_t loc, uint32_t own = 99) {
        mask |= 1u << loc;
        const uint32_t tag = own != 99 ? varying_tag_of_location(own) : varying_tag_of_name(name);
        tags[loc] = tag == varying_tag_of_location(loc) ? 0 : tag;
        at[name] = loc;
    }
};
VaryingLink link(const Stage& v, const Stage& f) { return link_varyings(v.mask, v.tags, f.mask, f.tags); }

// Every name both have meets, no two outputs share a Location, none is above the limit without need.
bool sound(const Stage& v, const Stage& f, const VaryingLink& l) {
    uint32_t seen = 0;
    for (const auto& [name, loc] : v.at) {
        const uint32_t to = l.to[loc];
        if (seen >> to & 1u) return false;
        seen |= 1u << to;
        if (const auto it = f.at.find(name); it != f.at.end() && it->second != to) return false;
        if (v.at.size() <= 28 && f.at.size() <= 28 && to > kVaryingMaxLocation) return false;
    }
    return seen == l.written;
}
}  // namespace

int main() {
    {
        Stage v, f;
        v.put("texcoord0", 0, 0); v.put("texcoord3", 3, 3); v.put("normal0", 20, 20);
        f.put("texcoord3", 3, 3);
        const VaryingLink l = link(v, f);
        check(!l.moved && l.written == v.mask && l.key().empty(), "names with Locations of their own: nothing moves");
    }
    {
        // Path of Exile 2: color3 at 25 in the vertex function, at 24 in the fragment function.
        Stage v, f;
        v.put("texcoord0", 0, 0); v.put("auto_a0", 24); v.put("color3", 25);
        f.put("texcoord0", 0, 0); f.put("color3", 24); f.put("auto_a0", 26);
        const VaryingLink l = link(v, f);
        check(l.moved && l.to[25] == 24 && l.to[24] == 26 && l.to[0] == 0 && sound(v, f, l), "two names change places");
        check(l.key() == "18>1a,19>18,", "the part's name says how");
    }
    {
        // One the fragment function does not read stands where another is read.
        Stage v, f;
        v.put("auto_a0", 24); v.put("auto_b0", 25);
        f.put("auto_a0", 25);
        const VaryingLink l = link(v, f);
        check(l.to[24] == 25 && l.to[25] != 25 && sound(v, f, l), "an unread output makes room");
    }
    {
        // A name with a Location of its own that was taken in one stage only.
        Stage v, f;
        v.put("color0", 23, 23);
        f.put("auto_c0", 23); f.put("color0", 24, 23);
        const VaryingLink l = link(v, f);
        check(l.to[23] == 24 && (f.mask & ~l.written) == 1u << 23, "a known name is found at another Location; an input without output stays one");
    }
    {
        Stage v, f;
        v.put("a", 5); f.put("b", 5);
        const VaryingLink l = link(v, f);
        check(!l.moved && l.written == 1u << 5, "no name in common: as before");
        const VaryingLink none = link_varyings(0, v.tags, f.mask, f.tags);
        check(!none.moved && none.written == 0, "no outputs");
        check(none.filled == f.mask && none.changes_module() && !l.changes_module() && l.filled == 0, "what no output feeds is filled");
    }
    std::mt19937 rng(7);
    for (int round = 0; round < 20000; ++round) {
        // Two stages out of one list of names, each with its own order of Locations.
        const uint32_t names = 1 + rng() % 31;
        const auto fill = [&](Stage& s, uint32_t keep) {
            std::vector<uint32_t> free;
            for (uint32_t i = 0; i < (names > 28 ? 31u : 28u); ++i) free.push_back(i);
            std::shuffle(free.begin(), free.end(), rng);
            for (uint32_t i = 0; i < names; ++i) {
                if (rng() % 100 < keep) s.put("auto_" + std::to_string(i) + "_x0", free[i]);
            }
        };
        Stage v, f;
        fill(v, 100);
        fill(f, 60);
        const VaryingLink l = link(v, f);
        if (!sound(v, f, l) || (f.mask & ~l.written)) {
            check(false, "random stages");
            break;
        }
    }
    check(true, "random stages");
    {
        const std::string name = varying_debug_name(0x8000BEEFu, "auto_a0");
        std::vector<uint32_t> w((name.size() + 4) / 4, 0);
        std::memcpy(w.data(), name.data(), name.size());
        check(varying_tag_in_name(w.data(), w.size()) == 0x8000BEEFu, "the tag is read back");
        w[2] = 0x7A7A7A7Au;
        check(varying_tag_in_name(w.data(), w.size()) == 0 && varying_tag_in_name(w.data(), 2) == 0, "another name is none");
    }
    {
        // Output 10 at Location 24, input 11 at Location 24, a BuiltIn output 12.
        std::vector<uint32_t> m{0x07230203u, 0x00010500u, 0, 100, 0};
        const auto op = [&](uint32_t code, std::initializer_list<uint32_t> a) {
            m.push_back(static_cast<uint32_t>(a.size() + 1) << 16 | code);
            m.insert(m.end(), a.begin(), a.end());
        };
        op(71, {10, 30, 24}); op(71, {11, 30, 24}); op(71, {12, 11, 0}); op(71, {13, 30, 3});
        op(59, {5, 10, 3}); op(59, {6, 11, 1}); op(59, {5, 12, 3}); op(59, {5, 13, 3});
        std::vector<uint32_t> want = m;
        want[5 + 3] = 26;
        Stage v, f;
        v.put("a", 24); v.put("texcoord3", 3, 3);
        f.put("a", 26);
        check(move_varying_outputs(m, link(v, f)) == 1 && m == want, "only the output's Location is written");
    }
    {
        // Inputs 2 (a float) and 5 (an integer) have no output: two more variables in the entry point's interface, written first.
        std::vector<uint32_t> m{0x07230203u, 0x00010500u, 0, 20, 0};
        const auto op = [](std::vector<uint32_t>& to, uint32_t code, std::initializer_list<uint32_t> a) {
            to.push_back(static_cast<uint32_t>(a.size() + 1) << 16 | code);
            to.insert(to.end(), a.begin(), a.end());
        };
        op(m, 15, {0, 4, 0x6E69616D, 0, 9});
        op(m, 71, {9, 30, 0});
        op(m, 19, {2}); op(m, 33, {3, 2}); op(m, 22, {6, 32}); op(m, 23, {7, 6, 4}); op(m, 32, {8, 3, 7}); op(m, 59, {8, 9, 3});
        op(m, 54, {2, 4, 0, 3}); op(m, 248, {5}); op(m, 253, {}); op(m, 56, {});
        std::vector<uint32_t> want{0x07230203u, 0x00010500u, 0, 31, 0};
        op(want, 15, {0, 4, 0x6E69616D, 0, 9, 23, 30});
        op(want, 71, {9, 30, 0}); op(want, 71, {23, 30, 2}); op(want, 71, {30, 30, 5});
        op(want, 19, {2}); op(want, 33, {3, 2}); op(want, 22, {6, 32}); op(want, 23, {7, 6, 4}); op(want, 32, {8, 3, 7}); op(want, 59, {8, 9, 3});
        op(want, 43, {6, 20, 0}); op(want, 43, {6, 21, 0x3F800000u}); op(want, 44, {7, 22, 20, 20, 20, 21}); op(want, 59, {8, 23, 3});
        op(want, 21, {24, 32, 0}); op(want, 23, {25, 24, 4}); op(want, 32, {26, 3, 25});
        op(want, 43, {24, 27, 0}); op(want, 43, {24, 28, 1}); op(want, 44, {25, 29, 27, 27, 27, 28}); op(want, 59, {26, 30, 3});
        op(want, 54, {2, 4, 0, 3}); op(want, 248, {5}); op(want, 62, {23, 22}); op(want, 62, {30, 29}); op(want, 253, {}); op(want, 56, {});
        const uint32_t own[32] = {};
        const VaryingLink l = link_varyings(1, own, 0x25, own, 0x20);
        check(l.filled == 0x24 && l.filled_int == 0x20 && l.key() == "+2,+5i,", "the inputs without an output");
        std::vector<uint32_t> same = m;
        check(fill_varying_outputs(same, link_varyings(1, own, 1, own)) == 0 && same == m, "a pair without a gap: the module as it is");
        check(fill_varying_outputs(m, l) == 2 && m == want, "they are written as (0, 0, 0, 1)");
    }
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
