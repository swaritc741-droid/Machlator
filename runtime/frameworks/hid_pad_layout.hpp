// The virtual gamepad as a USB HID device (iokit_hid.cpp): the list of its buttons and axes, the value of each for a state
// of the pad, and the input report.
//
// A game that reads the pad element by element (Unity's player) numbers buttons and axes by their place in the list, so the
// list comes in two orders:
//  - kDriver: the 360Controller driver's on a Mac, what a game made for the Mac knows. The left stick, the right stick, the
//    buttons (the d-pad first, A B X Y last), both triggers (tree());
//  - kXInput: that of an Xbox 360 pad on Windows as Unity numbers it there, for a Windows game converted to a Mac build,
//    whose input library still has the numbers of Windows. A B X Y LB RB Back Start LS RS; the left stick, both triggers
//    as one axis, the right stick, the d-pad as two axes.
// The input report is the same in both, the one the report descriptor describes: it is what such a pad sends over USB.
//
// Plain C++ without the runtime: tests/test_metal_logic/hid_pad_test.cpp drives it.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include "frameworks_core.hpp"

namespace machlator::frameworks::hid_pad {

enum class Order : uint8_t { kDriver, kXInput };

constexpr size_t kReportSize = 20;
using Report = std::array<uint8_t, kReportSize>;

struct ButtonDef {
    uint32_t vgp;    // VirtualGamepadButton
    uint32_t usage;  // button usage (1-based, = SDL index + 1)
    uint32_t bit;    // bit of the report: from bit 16 on, the XInput wButtons word
};
constexpr ButtonDef kButtons[] = {
    {kVgpDpadUp, 12, 16},  {kVgpDpadDown, 13, 17},     {kVgpDpadLeft, 14, 18},      {kVgpDpadRight, 15, 19},
    {kVgpMenu, 9, 20},     {kVgpOptions, 10, 21},      {kVgpLeftThumbstickButton, 7, 22},
    {kVgpRightThumbstickButton, 8, 23},                {kVgpLeftShoulder, 5, 24},   {kVgpRightShoulder, 6, 25},
    {kVgpHome, 11, 26},    {kVgpA, 1, 28},             {kVgpB, 2, 29},              {kVgpX, 3, 30},
    {kVgpY, 4, 31},
};
constexpr size_t kButtonCount = sizeof(kButtons) / sizeof(kButtons[0]);
// The same buttons with the same usages in the other order. The d-pad is here too, after what an XInput pad has.
constexpr ButtonDef kButtonsXInput[kButtonCount] = {
    {kVgpA, 1, 28},        {kVgpB, 2, 29},             {kVgpX, 3, 30},              {kVgpY, 4, 31},
    {kVgpLeftShoulder, 5, 24},                         {kVgpRightShoulder, 6, 25},  {kVgpOptions, 10, 21},
    {kVgpMenu, 9, 20},     {kVgpLeftThumbstickButton, 7, 22},                       {kVgpRightThumbstickButton, 8, 23},
    {kVgpDpadUp, 12, 16},  {kVgpDpadRight, 15, 19},    {kVgpDpadDown, 13, 17},      {kVgpDpadLeft, 14, 18},
    {kVgpHome, 11, 26},
};

struct AxisDef {
    uint32_t usage;  // Generic Desktop
    uint32_t size;   // bits
    int32_t lmin, lmax;
};
// LT, RT, LX, LY, RX, RY; +Y is down.
constexpr AxisDef kAxes[] = {
    {0x32, 8, 0, 255},          {0x35, 8, 0, 255},
    {0x30, 16, -32768, 32767},  {0x31, 16, -32768, 32767},
    {0x33, 16, -32768, 32767},  {0x34, 16, -32768, 32767},
};
constexpr size_t kAxisCount = sizeof(kAxes) / sizeof(kAxes[0]);
// The bit of the report where each of them starts.
constexpr uint32_t kAxisBit[kAxisCount] = {32, 40, 48, 64, 80, 96};
// LX, LY, RT - LT, RX, RY, the d-pad's X (+ is right) and Y (+ is up).
constexpr AxisDef kAxesXInput[] = {
    {0x30, 16, -32768, 32767},  {0x31, 16, -32768, 32767},  {0x32, 16, -32768, 32767},
    {0x33, 16, -32768, 32767},  {0x34, 16, -32768, 32767},
    {0x35, 16, -32768, 32767},  {0x36, 16, -32768, 32767},
};
constexpr size_t kAxisCountXInput = sizeof(kAxesXInput) / sizeof(kAxesXInput[0]);

inline const ButtonDef* buttons(Order o) { return o == Order::kXInput ? kButtonsXInput : kButtons; }
inline const AxisDef* axes(Order o) { return o == Order::kXInput ? kAxesXInput : kAxes; }
constexpr size_t axis_count(Order o) { return o == Order::kXInput ? kAxisCountXInput : kAxisCount; }

// Standard HID Hat Switch value (0=N, 1=NE, 2=E, 3=SE, 4=S, 5=SW, 6=W, 7=NW, 8=centered/null).
inline int64_t hat_value(uint32_t buttons) {
    const bool u = ((buttons >> kVgpDpadUp) & 1u) != 0;
    const bool d = ((buttons >> kVgpDpadDown) & 1u) != 0;
    const bool l = ((buttons >> kVgpDpadLeft) & 1u) != 0;
    const bool r = ((buttons >> kVgpDpadRight) & 1u) != 0;
    const int y = (u ? -1 : 0) + (d ? 1 : 0);
    const int x = (l ? -1 : 0) + (r ? 1 : 0);
    if (y < 0) return x > 0 ? 1 : (x < 0 ? 7 : 0);
    if (y > 0) return x > 0 ? 3 : (x < 0 ? 5 : 4);
    if (x > 0) return 2;
    if (x < 0) return 6;
    return 8;  // centered (out of logical 0..7 range -> GLFW_HAT_CENTERED)
}

inline int64_t axis_value(const AxisDef& a, float v) {
    if (!std::isfinite(v)) v = 0.0f;
    const double span = a.lmin < 0 ? 32767.0 : static_cast<double>(a.lmax);
    const double x = std::clamp(static_cast<double>(v), a.lmin < 0 ? -1.0 : 0.0, 1.0);
    return std::clamp<int64_t>(std::lround(x * span), a.lmin, a.lmax);
}

// The values of all inputs: the buttons, the axes, the hat switch (which only Java games are shown; it is a second form of
// the d-pad and not in the report). tree() says where each of them is listed.
struct Values {
    std::array<int64_t, kButtonCount + std::max(kAxisCount, kAxisCountXInput) + 1> v{};
    size_t count = 0;
};
inline Values values(Order o, const VirtualGamepadState& st) {
    Values out;
    for (size_t i = 0; i < kButtonCount; ++i) out.v[out.count++] = (st.buttons >> buttons(o)[i].vgp) & 1u;
    const auto down = [&st](uint32_t b) { return static_cast<float>((st.buttons >> b) & 1u); };
    const float driver[kAxisCount] = {st.lt, st.rt, st.lx, -st.ly, st.rx, -st.ry};
    const float xinput[kAxisCountXInput] = {st.lx, -st.ly, st.rt - st.lt, st.rx, -st.ry,
                                            down(kVgpDpadRight) - down(kVgpDpadLeft), down(kVgpDpadUp) - down(kVgpDpadDown)};
    const float* const in = o == Order::kXInput ? xinput : driver;
    for (size_t a = 0; a < axis_count(o); ++a) out.v[out.count++] = axis_value(axes(o)[a], in[a]);
    out.v[out.count++] = hat_value(st.buttons);
    return out;
}

// Whether the player uses the pad: a button, a stick well off its centre, a trigger pulled.
inline bool in_use(const VirtualGamepadState& st) {
    if (st.buttons != 0) return true;
    const Values n = values(Order::kDriver, st);
    for (size_t a = 0; a < kAxisCount; ++a) {
        if (std::llabs(n.v[kButtonCount + a]) > (kAxes[a].lmin < 0 ? 8000 : 30)) return true;
    }
    return false;
}

inline void put_bits(Report& r, uint32_t bit, uint32_t size, int64_t v) {
    for (uint32_t i = 0; i < size; ++i) {
        const uint32_t b = bit + i;
        if ((static_cast<uint64_t>(v) >> i) & 1u) {
            r[b / 8] = static_cast<uint8_t>(r[b / 8] | (1u << (b % 8)));
        } else {
            r[b / 8] = static_cast<uint8_t>(r[b / 8] & ~(1u << (b % 8)));
        }
    }
}

// The input report: type, length, the wButtons word, LT, RT, LX, LY, RX, RY, zeros.
inline Report report(const VirtualGamepadState& st) {
    Report r{};
    r[1] = static_cast<uint8_t>(kReportSize);
    const Values n = values(Order::kDriver, st);
    for (size_t i = 0; i < kButtonCount; ++i) put_bits(r, kButtons[i].bit, 1, n.v[i]);
    for (size_t a = 0; a < kAxisCount; ++a) put_bits(r, kAxisBit[a], kAxes[a].size, n.v[kButtonCount + a]);
    return r;
}

// IOHIDElementCollectionType.
constexpr uint32_t kPhysical = 0, kApplication = 1, kLogical = 2;

// One element of the device, in the order IOKit lists them: a collection, then what is in it.
struct Node {
    int parent;           // its place in the list; -1: the first one has none
    int input;            // its place in values(); -1: a collection
    uint32_t collection;  // the type of a collection
    uint32_t usage;       // and its usage (Generic Desktop)
};
// The driver's collections (kDescriptor): each stick is in one of its own and they come before the buttons, the triggers after
// them. A library that numbers the axes by their place gets X, Y, Rx, Ry, Z, Rz: Unity's player (read in its code: the buttons are
// counted by themselves, collections not at all) and InControl, whose profile of this driver took the resting triggers for
// a stick pushed to its corner as long as they were listed first (DREDGE turned by itself).
// The order of Windows, and Java's, which reads the pad through GLFW: all in the one collection, as values() has them.
inline std::vector<Node> tree(Order o, bool java) {
    std::vector<Node> t{{-1, -1, kApplication, 0x05}};
    const int axis = static_cast<int>(kButtonCount);
    if (o == Order::kXInput || java) {
        const int inputs = axis + static_cast<int>(axis_count(o)) + (java ? 1 : 0);
        for (int i = 0; i < inputs; ++i) t.push_back({0, i, 0, 0});
        return t;
    }
    t.push_back({0, -1, kLogical, 0x3A});
    for (int stick : {2, 4}) {  // LX, LY and RX, RY of kAxes
        const int at = static_cast<int>(t.size());
        t.push_back({1, -1, kPhysical, 0x01});
        t.push_back({at, axis + stick, 0, 0});
        t.push_back({at, axis + stick + 1, 0, 0});
    }
    for (int i = 0; i < axis; ++i) t.push_back({1, i, 0, 0});
    t.push_back({1, axis, 0, 0});
    t.push_back({1, axis + 1, 0, 0});
    return t;
}

// The descriptor of the report (kIOHIDReportDescriptorKey), whatever the order the elements are listed in, with the
// collections of tree(Order::kDriver). The triggers come before the sticks here: this is the order of the report's bytes.
constexpr uint8_t kDescriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01,              // Generic Desktop, Game Pad, Collection (Application)
    0x05, 0x01, 0x09, 0x3A, 0xA1, 0x02,              //   Generic Desktop, Counted Buffer, Collection (Logical)
    0x75, 0x08, 0x95, 0x02, 0x81, 0x01,              //     2 bytes constant: report type, length
    0x05, 0x09, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,  //     Button page, logical 0..1, 1 bit
    0x09, 0x0C, 0x09, 0x0D, 0x09, 0x0E, 0x09, 0x0F,  //     dpad up, down, left, right
    0x09, 0x09, 0x09, 0x0A, 0x09, 0x07, 0x09, 0x08,  //     start, back, left stick, right stick
    0x09, 0x05, 0x09, 0x06, 0x09, 0x0B,              //     LB, RB, guide
    0x95, 0x0B, 0x81, 0x02,                          //     11 x Input (Data, Var, Abs)
    0x95, 0x01, 0x81, 0x01,                          //     1 bit constant
    0x09, 0x01, 0x09, 0x02, 0x09, 0x03, 0x09, 0x04,  //     A, B, X, Y
    0x95, 0x04, 0x81, 0x02,                          //     4 x Input
    0x05, 0x01, 0x15, 0x00, 0x26, 0xFF, 0x00,        //     Generic Desktop, logical 0..255
    0x75, 0x08, 0x95, 0x01, 0x09, 0x32, 0x81, 0x02,  //     Z (left trigger)
    0x09, 0x35, 0x81, 0x02,                          //     Rz (right trigger)
    0x16, 0x00, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10,  //     logical -32768..32767, 16 bits
    0x05, 0x01, 0x09, 0x01, 0xA1, 0x00,              //     Generic Desktop, Pointer, Collection (Physical)
    0x95, 0x02, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31,  //       2 values
    0x81, 0x02,                                      //       X, Y (left stick, +Y down)
    0xC0,                                            //     End Collection
    0x05, 0x01, 0x09, 0x01, 0xA1, 0x00,              //     Generic Desktop, Pointer, Collection (Physical)
    0x95, 0x02, 0x05, 0x01, 0x09, 0x33, 0x09, 0x34,  //       2 values
    0x81, 0x02,                                      //       Rx, Ry (right stick)
    0xC0,                                            //     End Collection
    0x75, 0x08, 0x95, 0x06, 0x81, 0x01,              //     6 bytes constant
    0xC0,                                            //   End Collection (Logical)
    0xC0,                                            // End Collection (Application)
};

}  // namespace machlator::frameworks::hid_pad
