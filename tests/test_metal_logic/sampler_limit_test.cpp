// metal_runtime_sampler_limit.hpp: the most anisotropic filtering a game's samplers get (run_metal_logic_test.py).
#include "graphics/metal/metal_runtime_sampler_limit.hpp"

#include <cstdio>
#include <map>
#include <set>

using namespace machlator::gfx::metal;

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

struct Info {
    int name;
};
using Samplers = LimitedSamplers<Info, const int*>;

// A driver: every sampler is an object of its own that knows what it was made for, and a table.
struct Driver {
    struct Made {
        int id, name;
        uint32_t anisotropy;
    };
    std::vector<Made*> all;
    std::map<uint32_t, Samplers::Pair> table;
    std::set<uint32_t> refuses;

    ~Driver() {
        for (Made* m : all) delete m;
    }
    const int* one(int name, uint32_t anisotropy) {
        all.push_back(new Made{static_cast<int>(all.size()), name, anisotropy});
        return &all.back()->id;
    }
    Samplers::Pair make(const Info& info, uint32_t anisotropy) {
        if (refuses.count(anisotropy)) return {};
        return {one(info.name, anisotropy), one(info.name, anisotropy)};
    }
    uint32_t anisotropy(uint32_t slot) const { return all[static_cast<size_t>(*table.at(slot).plain)]->anisotropy; }
    int name(uint32_t slot) const { return all[static_cast<size_t>(*table.at(slot).plain)]->name; }

    // As the runtime does it for a sampler of the game.
    void add(Samplers& s, uint32_t slot, int name, uint32_t asked) {
        const Samplers::Pair made = make({name}, s.given(asked));
        table[slot] = made;
        s.add(slot, asked, {name}, made);
    }
    size_t change(Samplers& s, uint32_t most) {
        return s.change(most, [&](const Info& i, uint32_t a) { return make(i, a); },
                        [&](uint32_t slot, const Samplers::Pair& p) { table[slot] = p; });
    }
};

void test_as_asked() {
    Samplers s;
    Driver d;
    CHECK(s.most() == kAnisotropyAsAsked);
    for (uint32_t a : {2u, 4u, 8u, 16u}) CHECK(s.given(a) == a);
    d.add(s, 7, 70, 4);
    d.add(s, 9, 90, 2);
    CHECK(d.anisotropy(7) == 4 && d.anisotropy(9) == 2);
    CHECK(!s.differs(kAnisotropyAsAsked) && !s.differs(4) && !s.differs(16));  // a limit above what is asked changes nothing
    CHECK(s.differs(2) && s.differs(1));
}

void test_there_and_back() {
    Samplers s;
    Driver d;
    d.add(s, 7, 70, 4);
    d.add(s, 9, 90, 2);
    CHECK(d.change(s, 2) == 1);  // the one with 2 stays as it is
    CHECK(d.anisotropy(7) == 2 && d.anisotropy(9) == 2 && d.name(7) == 70 && d.name(9) == 90);
    CHECK(d.change(s, 1) == 2);
    CHECK(d.anisotropy(7) == 1 && d.anisotropy(9) == 1);
    CHECK(d.table.at(7).compare != nullptr);
    CHECK(d.change(s, kAnisotropyAsAsked) == 2);
    CHECK(d.anisotropy(7) == 4 && d.anisotropy(9) == 2 && d.name(7) == 70);
    // Going round again makes nothing new: every value of every sampler was made once.
    const size_t made = d.all.size();
    for (uint32_t most : {1u, 2u, 0u, 2u, 1u, 0u}) d.change(s, most);
    CHECK(d.all.size() == made);
    CHECK(d.anisotropy(7) == 4 && d.anisotropy(9) == 2);
    CHECK(d.change(s, kAnisotropyAsAsked) == 0);  // nothing to do: nothing is written
}

void test_made_under_a_limit() {
    Samplers s;
    Driver d;
    CHECK(!s.differs(1));  // no sampler yet: nothing to wait for
    CHECK(d.change(s, 1) == 0 && s.most() == 1);
    d.add(s, 3, 30, 4);  // the game makes it after the setting was applied
    CHECK(d.anisotropy(3) == 1);
    CHECK(!s.differs(1) && s.differs(2) && s.differs(kAnisotropyAsAsked));
    CHECK(d.change(s, kAnisotropyAsAsked) == 1 && d.anisotropy(3) == 4);
}

void test_a_refusal() {
    Samplers s;
    Driver d;
    d.add(s, 3, 30, 4);
    d.refuses.insert(2);
    CHECK(d.change(s, 2) == 0 && d.anisotropy(3) == 4);  // the place keeps a sampler that works
    CHECK(s.differs(2));
    d.refuses.clear();
    CHECK(d.change(s, 2) == 1 && d.anisotropy(3) == 2);  // and gets the right one when it can be made
}

}  // namespace

int main() {
    test_as_asked();
    test_there_and_back();
    test_made_under_a_limit();
    test_a_refusal();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
