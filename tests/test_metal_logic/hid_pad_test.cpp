// The virtual gamepad as a HID device: hid_pad_layout.hpp (its buttons, axes, values and report in both orders) and
// rewired_files.hpp (which Unity games get the order of Windows).
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#pragma GCC diagnostic ignored "-Wclass-memaccess"  // DictStore in frameworks_core.hpp, not used here
#include "engines/unity/rewired_files.hpp"
#include "frameworks/hid_pad_layout.hpp"

using namespace machlator::frameworks;
using namespace machlator::engines::unity;
using hid_pad::Order;

static int g_failed = 0, g_checks = 0;
#define CHECK(c)                                                  \
    do {                                                          \
        ++g_checks;                                               \
        if (!(c)) {                                               \
            ++g_failed;                                           \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);      \
        }                                                         \
    } while (0)

// The pad as it was before there were two orders (iokit_hid.cpp up to 0.6.3), copied: for all games but the converted ones
// nothing may differ from it.
namespace before {
struct ButtonDef { uint32_t vgp, usage, bit; };
constexpr ButtonDef kButtons[] = {
    {kVgpDpadUp, 12, 16},  {kVgpDpadDown, 13, 17},     {kVgpDpadLeft, 14, 18},      {kVgpDpadRight, 15, 19},
    {kVgpMenu, 9, 20},     {kVgpOptions, 10, 21},      {kVgpLeftThumbstickButton, 7, 22},
    {kVgpRightThumbstickButton, 8, 23},                {kVgpLeftShoulder, 5, 24},   {kVgpRightShoulder, 6, 25},
    {kVgpHome, 11, 26},    {kVgpA, 1, 28},             {kVgpB, 2, 29},              {kVgpX, 3, 30},
    {kVgpY, 4, 31},
};
constexpr size_t kButtonCount = 15, kAxisCount = 6, kHat = kButtonCount + kAxisCount;
struct AxisDef { uint32_t usage, bit, size; int32_t lmin, lmax; };
constexpr AxisDef kAxes[kAxisCount] = {
    {0x32, 32, 8, 0, 255},  {0x35, 40, 8, 0, 255},
    {0x30, 48, 16, -32768, 32767}, {0x31, 64, 16, -32768, 32767},
    {0x33, 80, 16, -32768, 32767}, {0x34, 96, 16, -32768, 32767},
};
int64_t axis_value(const AxisDef& a, float v) {
    if (!std::isfinite(v)) v = 0.0f;
    const double span = a.lmin < 0 ? 32767.0 : static_cast<double>(a.lmax);
    const double x = std::clamp(static_cast<double>(v), a.lmin < 0 ? -1.0 : 0.0, 1.0);
    return std::clamp<int64_t>(std::lround(x * span), a.lmin, a.lmax);
}
void put_bits(hid_pad::Report& r, uint32_t bit, uint32_t size, int64_t v) {
    for (uint32_t i = 0; i < size; ++i) {
        const uint32_t b = bit + i;
        const auto m = static_cast<uint8_t>(1u << (b % 8));
        r[b / 8] = static_cast<uint8_t>(((static_cast<uint64_t>(v) >> i) & 1u) ? r[b / 8] | m : r[b / 8] & ~m);
    }
}
struct Pad {
    int64_t value[kHat + 1] = {};
    hid_pad::Report report{};
    bool any = false, changed = false;
    Pad() {
        value[kHat] = 8;
        report[1] = 20;
    }
    void feed(const VirtualGamepadState& st) {
        int64_t nv[kHat + 1];
        for (size_t i = 0; i < kButtonCount; ++i) nv[i] = (st.buttons >> kButtons[i].vgp) & 1u;
        const float axes[kAxisCount] = {st.lt, st.rt, st.lx, -st.ly, st.rx, -st.ry};
        for (size_t a = 0; a < kAxisCount; ++a) nv[kButtonCount + a] = axis_value(kAxes[a], axes[a]);
        nv[kHat] = hid_pad::hat_value(st.buttons);
        any = st.buttons != 0;
        for (size_t a = 0; a < kAxisCount; ++a) any = any || std::llabs(nv[kButtonCount + a]) > (kAxes[a].lmin < 0 ? 8000 : 30);
        changed = false;
        for (size_t i = 0; i <= kHat; ++i) {
            if (value[i] == nv[i]) continue;
            changed = true;
            value[i] = nv[i];
            if (i < kButtonCount) put_bits(report, kButtons[i].bit, 1, nv[i]);
            else if (i < kHat) put_bits(report, kAxes[i - kButtonCount].bit, kAxes[i - kButtonCount].size, nv[i]);
        }
    }
};
}  // namespace before

static VirtualGamepadState pressed(std::initializer_list<uint32_t> buttons) {
    VirtualGamepadState st;
    for (uint32_t b : buttons) st.buttons |= 1u << b;
    return st;
}

static void the_macs_order_is_as_before() {
    CHECK(hid_pad::kButtonCount == before::kButtonCount && hid_pad::axis_count(Order::kDriver) == before::kAxisCount);
    for (size_t i = 0; i < before::kButtonCount; ++i) {
        CHECK(hid_pad::buttons(Order::kDriver)[i].vgp == before::kButtons[i].vgp);
        CHECK(hid_pad::buttons(Order::kDriver)[i].usage == before::kButtons[i].usage);
    }
    for (size_t a = 0; a < before::kAxisCount; ++a) {
        const hid_pad::AxisDef& n = hid_pad::axes(Order::kDriver)[a];
        const before::AxisDef& o = before::kAxes[a];
        CHECK(n.usage == o.usage && n.size == o.size && n.lmin == o.lmin && n.lmax == o.lmax);
    }
    before::Pad old;
    CHECK(hid_pad::report({}) == old.report);
    hid_pad::Values last = hid_pad::values(Order::kDriver, {});
    CHECK(last.count == before::kHat + 1);
    for (size_t i = 0; i <= before::kHat; ++i) CHECK(last.v[i] == old.value[i]);
    hid_pad::Report last_report = old.report;
    std::mt19937 rng(147);
    std::uniform_real_distribution<float> stick(-1.2f, 1.2f), trigger(-0.1f, 1.1f);
    const float odd[] = {0.0f, 1.0f, -1.0f, NAN, INFINITY, 0.118f, 0.2442f, -0.2442f};
    VirtualGamepadState st;
    int wrong = 0, in_use = 0;
    for (int n = 0; n < 200000; ++n) {
        switch (rng() % 5) {  // one thing at a time, and now and then nothing
            case 0: st.buttons ^= 1u << (rng() % kVgpButtonCount); break;
            case 1: st.buttons = 0; break;
            case 2: (rng() % 2 ? st.lx : st.ry) = rng() % 4 ? stick(rng) : odd[rng() % 8]; break;
            case 3: (rng() % 2 ? st.lt : st.rt) = rng() % 4 ? trigger(rng) : odd[rng() % 8]; break;
            default: if (rng() % 3 == 0) st = {}; break;
        }
        old.feed(st);
        const hid_pad::Values v = hid_pad::values(Order::kDriver, st);
        const hid_pad::Report r = hid_pad::report(st);
        bool same = r == old.report && hid_pad::in_use(st) == old.any;
        for (size_t i = 0; i <= before::kHat; ++i) same = same && v.v[i] == old.value[i];
        // hid_gamepad_feed tells the game of a change when the report or a value is another one.
        same = same && (r != last_report || v.v != last.v) == old.changed;
        wrong += !same;
        in_use += old.any;
        last = v;
        last_report = r;
    }
    CHECK(wrong == 0);
    CHECK(in_use > 10000 && in_use < 190000);
}

// Buttons and axes by their number, as a game counts them.
static int button_down(const VirtualGamepadState& st) {
    const hid_pad::Values v = hid_pad::values(Order::kXInput, st);
    int found = -1;
    for (size_t i = 0; i < hid_pad::kButtonCount; ++i) {
        if (v.v[i] == 0) continue;
        if (found >= 0) return -2;  // more than one
        found = static_cast<int>(i);
    }
    return found;
}
static int64_t axis(const VirtualGamepadState& st, size_t n) { return hid_pad::values(Order::kXInput, st).v[hid_pad::kButtonCount + n]; }

static void the_order_of_windows() {
    const uint32_t order[] = {kVgpA, kVgpB, kVgpX, kVgpY, kVgpLeftShoulder, kVgpRightShoulder, kVgpOptions, kVgpMenu,
                              kVgpLeftThumbstickButton, kVgpRightThumbstickButton, kVgpDpadUp, kVgpDpadRight, kVgpDpadDown,
                              kVgpDpadLeft, kVgpHome};
    CHECK(std::size(order) == hid_pad::kButtonCount && std::size(order) == kVgpButtonCount);
    for (size_t i = 0; i < std::size(order); ++i) CHECK(button_down(pressed({order[i]})) == static_cast<int>(i));
    CHECK(button_down({}) == -1);
    CHECK(hid_pad::axis_count(Order::kXInput) == 7);
    const hid_pad::Values rest = hid_pad::values(Order::kXInput, {});
    CHECK(rest.count == hid_pad::kButtonCount + 7 + 1 && rest.count == rest.v.size());
    for (size_t i = 0; i + 1 < rest.count; ++i) CHECK(rest.v[i] == 0);

    VirtualGamepadState st;
    st.lx = 1.0f, st.ly = 1.0f, st.rx = -1.0f, st.ry = -0.5f;
    CHECK(axis(st, 0) == 32767 && axis(st, 1) == -32767 && axis(st, 3) == -32767 && axis(st, 4) == 16384 && axis(st, 2) == 0);
    st = {};
    st.rt = 1.0f;
    CHECK(axis(st, 2) == 32767);
    st.lt = 1.0f;
    CHECK(axis(st, 2) == 0 && hid_pad::in_use(st));  // both pulled: the axis is at rest, the pad is not
    st.rt = 0.0f;
    CHECK(axis(st, 2) == -32767);
    st.lt = NAN;
    CHECK(axis(st, 2) == 0);
    CHECK(axis(pressed({kVgpDpadRight}), 5) == 32767 && axis(pressed({kVgpDpadLeft}), 5) == -32767);
    CHECK(axis(pressed({kVgpDpadUp}), 6) == 32767 && axis(pressed({kVgpDpadDown}), 6) == -32767);
    CHECK(axis(pressed({kVgpDpadUp}), 5) == 0 && axis(pressed({kVgpDpadLeft, kVgpDpadRight}), 5) == 0);
    // The hat switch comes last here as well.
    CHECK(rest.v[rest.count - 1] == 8);
    const hid_pad::Values up = hid_pad::values(Order::kXInput, pressed({kVgpDpadUp, kVgpDpadRight}));
    CHECK(up.v[up.count - 1] == 1);
    // One button, one place: no two of a list are the same.
    for (Order o : {Order::kDriver, Order::kXInput}) {
        uint32_t vgp = 0, usage = 0, axes = 0;
        for (size_t i = 0; i < hid_pad::kButtonCount; ++i) {
            const hid_pad::ButtonDef& b = hid_pad::buttons(o)[i];
            vgp |= 1u << b.vgp;
            usage |= 1u << b.usage;
            for (const hid_pad::ButtonDef& d : hid_pad::kButtons) CHECK(d.vgp != b.vgp || (d.usage == b.usage && d.bit == b.bit));
        }
        for (size_t a = 0; a < hid_pad::axis_count(o); ++a) axes |= 1u << (hid_pad::axes(o)[a].usage - 0x30);
        CHECK(vgp == (1u << kVgpButtonCount) - 1 && usage == (1u << 16) - 2);
        CHECK(__builtin_popcount(axes) == static_cast<int>(hid_pad::axis_count(o)));
    }
}

// The descriptor, read as HID says: the fields it puts into the report are where report() writes them.
static void the_descriptor_describes_the_report() {
    uint32_t page = 0, size = 0, count = 0, bit = 0;
    int32_t lmin = 0, lmax = 0;
    std::vector<uint32_t> usages;
    size_t buttons = 0, axes = 0;
    // The collections it opens are those of the list of elements, and each input is in the same one.
    const std::vector<hid_pad::Node> tree = hid_pad::tree(Order::kDriver, false);
    std::vector<int> open{-1};
    int last = -1;
    const auto parent_of = [&](size_t input) {
        for (const hid_pad::Node& n : tree) if (n.input == static_cast<int>(input)) return n.parent;
        return -2;
    };
    const uint8_t* p = hid_pad::kDescriptor;
    const uint8_t* const end = p + sizeof(hid_pad::kDescriptor);
    while (p < end) {
        const uint8_t item = *p++;
        const uint32_t len = (item & 3u) == 3u ? 4u : (item & 3u);
        uint32_t raw = 0;
        for (uint32_t i = 0; i < len; ++i) raw |= static_cast<uint32_t>(*p++) << (8 * i);
        const auto value = static_cast<int32_t>(len == 1 ? static_cast<int8_t>(raw) : len == 2 ? static_cast<int16_t>(raw) : raw);
        switch (item & 0xFCu) {
            case 0x04: page = raw; break;
            case 0x08: usages.push_back(raw); break;
            case 0x14: lmin = value; break;
            case 0x24: lmax = value; break;
            case 0x74: size = raw; break;
            case 0x94: count = raw; break;
            case 0xA0:
                for (++last; last < static_cast<int>(tree.size()) && tree[last].input >= 0;) ++last;
                CHECK(last < static_cast<int>(tree.size()) && tree[last].parent == open.back() && tree[last].collection == raw);
                CHECK(page == 1 && usages.size() == 1 && usages[0] == tree[last].usage);
                open.push_back(last);
                usages.clear();
                break;
            case 0xC0: open.pop_back(); break;
            case 0x80:
                CHECK((raw & 1u) || usages.size() == count);
                for (uint32_t i = 0; i < count; ++i, bit += size) {
                    if (raw & 1u) continue;  // constant
                    if (page == 9) {
                        CHECK(size == 1 && hid_pad::kButtons[buttons].usage == usages[i] && hid_pad::kButtons[buttons].bit == bit);
                        CHECK(parent_of(buttons) == open.back());
                        ++buttons;
                    } else {
                        const hid_pad::AxisDef& a = hid_pad::kAxes[axes];
                        CHECK(page == 1 && a.usage == usages[i] && a.size == size && a.lmin == lmin && a.lmax == lmax);
                        CHECK(hid_pad::kAxisBit[axes] == bit && parent_of(hid_pad::kButtonCount + axes) == open.back());
                        ++axes;
                    }
                }
                usages.clear();
                break;
            default: break;
        }
    }
    CHECK(p == end && buttons == hid_pad::kButtonCount && axes == hid_pad::kAxisCount);
    CHECK(open.size() == 1);
    CHECK(bit == hid_pad::kReportSize * 8);
}

// The numbers a library gives the axes and the buttons by their place in the list of elements.
static void the_list_of_elements() {
    const auto listed = [](Order o, bool java, std::vector<uint32_t>& axes, std::vector<uint32_t>& buttons) {
        const std::vector<hid_pad::Node> t = hid_pad::tree(o, java);
        std::vector<int> seen;
        CHECK(t[0].parent == -1 && t[0].input == -1 && t[0].collection == hid_pad::kApplication && t[0].usage == 5);
        for (size_t i = 1; i < t.size(); ++i) {
            CHECK(t[i].parent >= 0 && t[i].parent < static_cast<int>(i) && t[t[i].parent].input == -1);
            // Depth first: what follows a collection's last element is not in it any more.
            CHECK(t[i].parent == static_cast<int>(i) - 1 || t[i].parent == t[i - 1].parent || t[i].parent == t[t[i - 1].parent].parent);
            if (t[i].input < 0) continue;
            seen.push_back(t[i].input);
            const auto n = static_cast<size_t>(t[i].input);
            if (n < hid_pad::kButtonCount) buttons.push_back(hid_pad::buttons(o)[n].usage);
            else axes.push_back(n - hid_pad::kButtonCount < hid_pad::axis_count(o) ? hid_pad::axes(o)[n - hid_pad::kButtonCount].usage : 0x39);
        }
        std::sort(seen.begin(), seen.end());
        CHECK(seen.size() == hid_pad::values(o, {}).count - (java ? 0 : 1));  // each value once; the hat switch for Java only
        for (size_t i = 0; i < seen.size(); ++i) CHECK(seen[i] == static_cast<int>(i));
    };
    using List = std::vector<uint32_t>;
    const List pad{12, 13, 14, 15, 9, 10, 7, 8, 5, 6, 11, 1, 2, 3, 4};
    List axes, buttons;
    listed(Order::kDriver, false, axes, buttons);
    CHECK((axes == List{0x30, 0x31, 0x33, 0x34, 0x32, 0x35}) && buttons == pad);  // the sticks, then the triggers
    axes.clear(), buttons.clear();
    listed(Order::kDriver, true, axes, buttons);
    CHECK((axes == List{0x32, 0x35, 0x30, 0x31, 0x33, 0x34, 0x39}) && buttons == pad);
    axes.clear(), buttons.clear();
    listed(Order::kXInput, false, axes, buttons);
    CHECK((axes == List{0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36}) && buttons.size() == hid_pad::kButtonCount && buttons[0] == 1);
    CHECK(hid_pad::tree(Order::kXInput, true).size() == 1 + hid_pad::values(Order::kXInput, {}).count);
}

static void which_games() {
    using Files = std::vector<std::string>;
    // Risk of Rain 2 as Risk2Mac converts it (its managed/inputs.json).
    const RewiredFiles ror2 = rewired_files(Files{".", "..", "RoR2.dll", "Rewired_Windows_Functions.dll", "Rewired_Windows.dll",
                                                  "Rewired_CSharp.dll", "Rewired_Core.dll", "UnityEngine.dll"});
    CHECK(ror2.converted() && ror2.names.size() == 4 && ror2.names[0] == "Rewired_CSharp.dll");
    // Builds for the Mac: Kingdom Two Crowns and Vampire Survivors, older versions of the library, one with other systems' parts.
    CHECK(!rewired_files(Files{"Rewired_Core.dll", "Rewired_OSX.dll"}).converted());
    CHECK(!rewired_files(Files{"Rewired_Core.dll", "Rewired_OSX_Lib.dll"}).converted());
    CHECK(!rewired_files(Files{"Rewired_Core.dll", "Rewired_Linux.dll", "Rewired_OSX.dll", "Rewired_Windows.dll"}).converted());
    // No part for a system, no Rewired, no folder; what is not a library does not count.
    CHECK(!rewired_files(Files{"Rewired_Core.dll"}).converted());
    CHECK(!rewired_files(Files{"Assembly-CSharp.dll", "UnityEngine.dll"}).converted());
    CHECK(!rewired_files(Files{}).converted());
    CHECK(!rewired_files(Files{"Rewired_Core.dll", "Rewired_Windows.xml", "Rewired_Windows", "Rewired_", ".dll"}).converted());
    CHECK(rewired_files(Files{"Rewired_Windows.dll", "Rewired_OSX.xml"}).converted());

    const RewiredFiles mac = rewired_files(Files{"Rewired_Core.dll", "Rewired_OSX.dll"});
    CHECK(pad_as_on_windows(ror2, nullptr) && !pad_as_on_windows(mac, nullptr) && !pad_as_on_windows({}, nullptr));
    CHECK(!pad_as_on_windows(ror2, "0") && pad_as_on_windows(mac, "1") && pad_as_on_windows({}, "1"));
    CHECK(pad_as_on_windows(ror2, "") && !pad_as_on_windows(mac, "yes"));
}

int main() {
    the_macs_order_is_as_before();
    the_order_of_windows();
    the_descriptor_describes_the_report();
    the_list_of_elements();
    which_games();
    std::printf("hid_pad: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
