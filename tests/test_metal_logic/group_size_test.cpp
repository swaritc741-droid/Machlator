// metal_runtime_group_size.hpp: the size of a kernel's thread group before its first dispatch (run_metal_logic_test.py).
#include "graphics/metal/metal_runtime_group_size.hpp"

#include <cstdio>
#include <thread>

using namespace machlator::gfx::metal;
using namespace machlator::gfx::metal::air;

static int g_checks = 0, g_failed = 0;
#define CHECK(x)                                              \
    do {                                                      \
        ++g_checks;                                           \
        if (!(x)) {                                           \
            ++g_failed;                                       \
            std::printf("FAILED line %d: %s\n", __LINE__, #x); \
        }                                                     \
    } while (0)

// A module as the decoder leaves it: !0 = !{!"air.max_work_group_size", i32 threads}.
static AirModule module_with(uint64_t threads, const char* names) {
    AirModule m;
    AirValue v{};
    v.u_val = threads;
    m.values.push_back(v);
    AirMdNode text, value, pair;
    text.is_str = true;
    text.str = "air.max_work_group_size";
    value.is_val = true;
    value.val_idx = 0;
    pair.elems = {1, 2};
    m.md_nodes = {text, value, pair};
    m.strtab = names;
    return m;
}

int main() {
    const auto row = [](uint32_t n) { return group_class(n, KernelWrites::kBuffers); };
    const auto picture = [](uint32_t n) { return group_class(n, KernelWrites::kPicture); };
    const auto volume = [](uint32_t n) { return group_class(n, KernelWrites::kVolume); };

    // What the kernels of Path of Exile 2 say, and what the game dispatched them with (logs of 0.5.63 - 0.5.68).
    CHECK(group_class_of(module_with(64, "mainair.fma.f32air.atomic.global.add.s.i32air.sample_texture_2d.v4f32")) == row(64));
    CHECK(group_class_of(module_with(64, "mainIterationair.write_texture_2d.s.v4i32air.read_texture_2d.v4f32")) == picture(64));
    CHECK((usual_group(row(64)) == GroupSize{64, 1, 1}));
    CHECK((usual_group(row(256)) == GroupSize{256, 1, 1}));
    CHECK((usual_group(picture(64)) == GroupSize{8, 8, 1}));
    CHECK((usual_group(picture(32)) == GroupSize{8, 4, 1}));

    CHECK((usual_group(picture(1)) == GroupSize{1, 1, 1}));
    CHECK((usual_group(picture(128)) == GroupSize{16, 8, 1}));
    CHECK((usual_group(picture(256)) == GroupSize{16, 16, 1}));
    CHECK((usual_group(volume(64)) == GroupSize{4, 4, 4}));
    CHECK((usual_group(volume(512)) == GroupSize{8, 8, 8}));
    CHECK(!usual_group(volume(32)));
    CHECK(!usual_group(picture(96)));
    CHECK((usual_group(row(96)) == GroupSize{96, 1, 1}));
    CHECK(!usual_group(0));

    // Writes of both kinds: the volume decides. A buffer texture is a buffer.
    CHECK(group_class_of(module_with(64, "air.write_texture_2d.v4f32air.write_texture_3d.v4f32")) == volume(64));
    CHECK(group_class_of(module_with(64, "air.write_texture_2d_array.v4f32")) == picture(64));
    CHECK(group_class_of(module_with(64, "air.write_texture_buffer_1d.v4f32")) == row(64));

    // Shaders that do not say it, or say nonsense.
    CHECK(group_class_of(AirModule{}) == 0);
    CHECK(group_class_of(module_with(0, "")) == 0);
    CHECK(group_class_of(module_with(1u << 20, "")) == 0);
    {
        AirModule m = module_with(64, "");
        m.values.clear();
        CHECK(group_class_of(m) == 0);
        m = module_with(64, "");
        m.md_nodes[2].elems = {1, 9};
        CHECK(group_class_of(m) == 0);
        m.md_nodes[2].elems = {1};
        CHECK(group_class_of(m) == 0);
        m.md_nodes[2].elems = {1, 1};
        CHECK(group_class_of(m) == 0);
    }

    // The game's own dispatches count for more than the rule, once there are more of them.
    {
        GroupSizes s;
        const GroupSize other{4, 4, 4}, usual{64, 1, 1};
        CHECK(s.likely(row(64)) == usual);
        CHECK(!s.dispatched(row(64), other));
        CHECK(s.likely(row(64)) == usual);
        CHECK(!s.dispatched(row(64), other));
        CHECK(s.likely(row(64)) == other);
        CHECK(s.dispatched(row(64), other));
        CHECK(!s.dispatched(row(64), usual));
        CHECK(s.likely(row(64)) == other);
        CHECK((s.likely(picture(64)) == GroupSize{8, 8, 1}));  // another class is not touched
        // A class with no usual size learns it from the first.
        CHECK(!s.likely(volume(32)));
        CHECK(!s.dispatched(volume(32), GroupSize{4, 4, 2}));
        CHECK((s.likely(volume(32)) == GroupSize{4, 4, 2}));
    }

    // A game whose shaders do not say it is left alone after a few.
    {
        GroupSizes s;
        int asked = 0;
        for (int i = 0; i < 5000; ++i) {
            if (s.worth_asking()) ++asked, s.note_answer(false);
        }
        CHECK(asked == 32);
        GroupSizes all;
        asked = 0;
        for (int i = 0; i < 5000; ++i) {
            if (all.worth_asking()) ++asked, all.note_answer(true);
        }
        CHECK(asked == 5000);
        // Hundreds of questions before the first answer (Path of Exile 2 as it loads an area) refuse none.
        GroupSizes burst;
        asked = 0;
        for (int i = 0; i < 600; ++i) asked += burst.worth_asking();
        for (int i = 0; i < 600; ++i) burst.note_answer(i % 2 == 0);
        for (int i = 0; i < 400; ++i) asked += burst.worth_asking();
        CHECK(asked == 1000);
    }

    // Kernels by the thousand of which none is dispatched: 256 are built. One in eight dispatched: all are.
    {
        GroupSizes none, some;
        int built = 0;
        for (int i = 0; i < 5600; ++i) {
            if (none.may_build()) ++built, none.note_built();
        }
        CHECK(built == 256);
        built = 0;
        for (int i = 0; i < 5600; ++i) {
            if (some.may_build()) ++built, some.note_built();
            if (i % 8 == 0) some.note_used();
        }
        CHECK(built == 5600);
    }

    // Shaders that say nothing: only for a program that has told the size, and what it dispatches counts.
    {
        GroupSizes s;
        CHECK(!s.has_unsaid() && !s.likely(kSaysNothing));
        for (int i = 0; i < 40; ++i) s.note_answer(false);
        CHECK(!s.worth_asking());
        s.set_unsaid({32, 1, 1});
        CHECK(s.has_unsaid() && s.worth_asking());
        CHECK((s.likely(kSaysNothing) == GroupSize{32, 1, 1}));
        CHECK(!s.likely(0));
        CHECK((s.likely(row(64)) == GroupSize{64, 1, 1}));
        CHECK(s.dispatched(kSaysNothing, {32, 1, 1}));
        CHECK(!s.dispatched(kSaysNothing, {8, 8, 1}));
        CHECK((s.likely(kSaysNothing) == GroupSize{32, 1, 1}));
        for (int i = 0; i < 3; ++i) s.dispatched(kSaysNothing, {8, 8, 1});
        CHECK((s.likely(kSaysNothing) == GroupSize{8, 8, 1}));
        s.set_unsaid({});
        CHECK(!s.has_unsaid());
    }

    // Several threads at once.
    {
        GroupSizes s;
        std::vector<std::thread> threads;
        for (uint32_t t = 0; t < 4; ++t) {
            threads.emplace_back([&s, t] {
                for (uint32_t i = 0; i < 2000; ++i) {
                    s.dispatched(group_class(32u << (i % 4), KernelWrites::kBuffers), {32u << (i % 4), 1, 1});
                    s.likely(group_class(64, static_cast<KernelWrites>(t % 3)));
                    s.worth_asking();
                    s.note_answer(true);
                    s.may_build();
                    s.note_built();
                }
            });
        }
        for (auto& t : threads) t.join();
        CHECK(s.built() == 8000);
        CHECK((s.likely(row(128)) == GroupSize{128, 1, 1}));
    }
    std::printf("group size: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
