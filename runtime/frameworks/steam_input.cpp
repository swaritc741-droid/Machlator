// ISteamInput for a game that runs without a Steam client (the offline Steam API of darwin_compat_shims.cpp).
//
// Some games take their pads from Steam Input and from nowhere else: No Man's Sky (2026-12-19) installs GameController
// handlers, which did fire, but only cTkInputManagerSteam::SyncControllers ever adds a pad to its input port, so with "no
// controllers" answered here every press was lost. This is the interface (SteamInput006, 48 methods) over the launcher's
// virtual pad, shown as an Xbox One pad, with the layout file the game itself ships (steam_input_layout.hpp).
//
// Nothing here is about who owns the game: the interface is handed out by the same switch as the rest of the offline API.
// Without an explicit or bundled layout a game sees no Steam controller and goes on with GameController or IOKit.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../core/logger.hpp"
#include "frameworks_core.hpp"
#include "steam_input.hpp"
#include "steam_input_layout.hpp"

// The game's own file calls (darwin_errno_fs.cpp); absent in the PC tests.
extern "C" {
__attribute__((weak)) int darwin_open(const char* path, int oflag, ...);
__attribute__((weak)) ssize_t darwin_read(int fd, void* buf, size_t n);
__attribute__((weak)) int darwin_close(int fd);
}

namespace machlator::frameworks {
namespace {

namespace si = steam_input;
constexpr const char* kTag = "MLR_STEAM_INPUT";

constexpr uint64_t kController = 0x1001;          // InputHandle_t of the one pad
constexpr uint64_t kAllControllers = UINT64_MAX;  // STEAM_INPUT_HANDLE_ALL_CONTROLLERS
constexpr int kTypeXboxOne = 3;                   // ESteamInputType
constexpr int kMaxOrigins = 8;                    // STEAM_INPUT_MAX_ORIGINS
constexpr int kMaxLayers = 16;                    // STEAM_INPUT_MAX_ACTIVE_LAYERS
constexpr int kNoticeConnected = 2801, kNoticeLayout = 2803, kNoticeLast = 2804;
// The layout's notice follows the connection's by this much, as Steam's does (it loads the layout when the pad is there).
// A game that activates its set on that notice does so for the pads it knows by then: No Man's Sky.
constexpr int64_t kLayoutDelayNs = 250'000'000;
constexpr int kLoggedPresses = 40;

struct Callback {
    void* object = nullptr;  // CCallbackBase*
    int id = 0;
};

std::mutex g_mtx;  // everything below
si::Layout g_layout;
si::Evaluator g_eval;

// From the game's profile (set_steam_input_defaults): what the Steam client would know of the game.
SteamInputDefaults g_defaults;
// The OS mouse under the layout. An analog action the manifest marks "input_mode" "absolute_mouse" with "os_mouse" "1"
// is one Steam moves the pointer with, and the game reads the same motion as absolute mouse deltas; the guest mouse is
// moved, so no second pointer is drawn (Tiny Glade's right stick). The two lists below come from the profile.
struct {
    std::vector<int> cursor;      // analog actions that move the mouse
    std::vector<int> screen_y;    // analog actions read with down positive
    std::vector<int> click_sets;  // action sets whose triggers are the primary mouse button
    int64_t last_frame = 0;
    float dx = 0, dy = 0;         // the last frame's step, as the cursor actions report it
    bool pressed = false;         // the primary mouse button, as a trigger holds it
} g_mouse;
bool g_loaded = false, g_connected = false, g_layout_told = false;
int64_t g_connected_ns = 0;
std::vector<Callback> g_callbacks;
std::vector<uint8_t> g_was_down;  // per digital action: for the log
int g_logged = 0;

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool read_file(const std::string& path, std::string& out) {
    out.clear();
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        // A path as the game knows it: another spelling of its letters, a Mac's folder.
        const int fd = darwin_open && darwin_read && darwin_close ? darwin_open(path.c_str(), 0 /* O_RDONLY */) : -1;
        if (fd < 0) return false;
        char part[16384];
        for (ssize_t n; (n = darwin_read(fd, part, sizeof(part))) > 0 && out.size() < (8u << 20);) out.append(part, static_cast<size_t>(n));
        darwin_close(fd);
        return !out.empty();
    }
    char buf[16384];
    for (size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0 && out.size() < (8u << 20);) out.append(buf, n);
    std::fclose(f);
    return !out.empty();
}

// g_mtx held: the pad as the launcher holds it now; the first use (or a pad that is there) connects it.
void refresh_locked() {
    if (!g_loaded) return;
    bool used = false;
    const int64_t now = now_ns();
    const VirtualGamepadState st = polled_gamepad_state(now, used);
    if (!g_connected && (used || gamepad_present())) {
        g_connected = true;
        g_connected_ns = now;
        MLR_LOGI(kTag, "Steam Input: the pad is connected (%s)", used ? "the player used it" : "the launcher says there is one");
    }
    const auto on = [&](VirtualGamepadButton b) { return (st.buttons >> b & 1u) != 0; };
    si::Pad p;
    p.a = on(kVgpA);
    p.b = on(kVgpB);
    p.x = on(kVgpX);
    p.y = on(kVgpY);
    p.lb = on(kVgpLeftShoulder);
    p.rb = on(kVgpRightShoulder);
    p.start = on(kVgpMenu);
    p.back = on(kVgpOptions);
    p.ls = on(kVgpLeftThumbstickButton);
    p.rs = on(kVgpRightThumbstickButton);
    p.up = on(kVgpDpadUp);
    p.down = on(kVgpDpadDown);
    p.left = on(kVgpDpadLeft);
    p.right = on(kVgpDpadRight);
    p.lx = st.lx;
    p.ly = st.ly;
    p.rx = st.rx;
    p.ry = st.ry;
    p.lt = st.lt;
    p.rt = st.rt;
    g_eval.feed(p, now);
}
bool has(const std::vector<int>& v, int i) { return i >= 0 && std::find(v.begin(), v.end(), i) != v.end(); }
bool is_pad(uint64_t h) { return h == kController || h == kAllControllers; }
int index_of_handle(uint64_t h) { return h == 0 || h > 1'000'000 ? -1 : static_cast<int>(h) - 1; }
uint64_t handle_of_index(int i) { return static_cast<uint64_t>(i + 1); }

// --- Structures of isteaminput.h (pack 1) ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct DigitalData {
    bool state, active;
};
struct AnalogData {
    int32_t mode;
    float x, y;
    bool active;
};
#pragma pack(pop)
static_assert(sizeof(DigitalData) == 2 && sizeof(AnalogData) == 13);
struct MotionData {
    float v[10];
};

// The analog actions of a manifest that move the OS mouse, in every action set and layer.
std::vector<std::string> os_mouse_actions(const std::string& manifest) {
    std::vector<std::string> out;
    si::KeyValue root;
    if (!si::KeyValueParser::parse(manifest, root)) return out;
    for (const si::KeyValue& top : root.children) {
        for (const char* kind : {"actions", "action_layers"}) {
            const si::KeyValue* all = top.find(kind);
            if (!all) continue;
            for (const si::KeyValue& set : all->children) {
                const si::KeyValue* sticks = set.find("StickPadGyro");
                if (!sticks) continue;
                for (const si::KeyValue& a : sticks->children) {
                    if (a.block && si::lower(a.text("input_mode")) == "absolute_mouse" && a.text("os_mouse") == "1") {
                        out.push_back(a.key);
                    }
                }
            }
        }
    }
    return out;
}

// g_mtx held: action and set names to indices of the loaded layout; names it does not have are left out.
std::vector<int> analog_indices(const std::vector<std::string>& names) {
    std::vector<int> out;
    for (const std::string& n : names) {
        if (const int i = si::Layout::index_of(g_layout.analog, n); i >= 0) out.push_back(i);
    }
    return out;
}
std::vector<int> set_indices(const std::vector<std::string>& names) {
    std::vector<int> out;
    for (const std::string& n : names) {
        if (const int i = g_layout.set_index(n); i >= 0) out.push_back(i);
    }
    return out;
}

// --- The methods, in the order of ISteamInput (SteamInput006) -------------------------------------------------------
bool load_manifest(const char* path, bool fallback) {
    if (!path || !*path) return false;
    std::string text;
    if (!read_file(path, text)) {
        MLR_LOGW(kTag, "Steam Input: the game's action manifest cannot be read: %s", path);
        return false;
    }
    const std::vector<std::string> cursor_names = os_mouse_actions(text);
    std::string file = si::layout_path_from_manifest(text);
    if (file.empty()) {
        MLR_LOGW(kTag, "Steam Input: the action manifest names no layout for a pad: %s", path);
        return false;
    }
    if (file[0] != '/') {
        const std::string manifest(path);
        const size_t slash = manifest.rfind('/');
        if (slash != std::string::npos) file = manifest.substr(0, slash + 1) + file;
    }
    si::Layout l;
    if (!read_file(file, text) || !l.load(text)) {
        MLR_LOGW(kTag, "Steam Input: the layout file cannot be read: %s", file.c_str());
        return false;
    }
    size_t bindings = 0;
    for (const si::ActionSet& s : l.sets) bindings += s.bindings.size() + s.analogs.size();
    MLR_LOGI(kTag, "Steam Input: layout %s: %zu action sets and layers, %zu button and %zu analog actions, %zu bindings%s",
             file.c_str(), l.sets.size(), l.digital.size(), l.analog.size(), bindings,
             l.skipped ? " (some with an activator not known here were left out)" : "");
    note_gamepad_read_by_game();
    bool release;
    {
        std::lock_guard lock(g_mtx);
        if (fallback && g_loaded) return true;  // never replace an explicit layout
        g_layout = std::move(l);
        g_eval.set_layout(&g_layout);
        release = g_mouse.pressed;
        g_mouse = {};
        g_mouse.cursor = analog_indices(cursor_names);
        g_mouse.screen_y = analog_indices(g_defaults.screen_y_actions);
        g_mouse.click_sets = set_indices(g_defaults.trigger_click_sets);
        for (const int i : g_mouse.cursor) {
            MLR_LOGI(kTag, "Steam Input: '%s' moves the mouse (absolute_mouse with os_mouse in the manifest)",
                     g_layout.analog[i].c_str());
        }
        if (!g_mouse.screen_y.empty() || !g_mouse.click_sets.empty()) {
            MLR_LOGI(kTag, "Steam Input: from the game's profile: %zu analog actions read with down positive, %zu action sets "
                     "with the triggers as the mouse button", g_mouse.screen_y.size(), g_mouse.click_sets.size());
        }
        g_was_down.assign(g_layout.digital.size(), 0);
        g_loaded = true;
        g_layout_told = false;
    }
    if (release) push_mouse_button(kMouseLeft, false);
    return true;
}

bool in_set_manifest(void*, const char* path) { return load_manifest(path, false); }

bool in_init(void*, bool explicit_frames) {
    MLR_LOGI(kTag, "Steam Input: Init(%s)", explicit_frames ? "the game runs the frames" : "with the callbacks");
    std::string manifest;
    {
        std::lock_guard lock(g_mtx);
        if (g_loaded || g_defaults.manifest.empty()) return true;
        manifest = g_defaults.manifest;
    }
    MLR_LOGI(kTag, "Steam Input: no action manifest from the game yet; the one its profile names: %s", manifest.c_str());
    load_manifest(manifest.c_str(), true);
    return true;
}

bool in_shutdown(void*) {
    bool release;
    {
        std::lock_guard lock(g_mtx);
        release = std::exchange(g_mouse.pressed, false);
        g_mouse.last_frame = 0;
        g_mouse.dx = g_mouse.dy = 0;
    }
    if (release) push_mouse_button(kMouseLeft, false);
    return true;
}

void in_run_frame(void*, bool) {
    float dx = 0, dy = 0;
    bool press = false, change = false;
    {
        std::lock_guard lock(g_mtx);
        if (g_mouse.cursor.empty() && g_mouse.click_sets.empty()) return;
        g_mouse.dx = g_mouse.dy = 0;
        const int64_t now = now_ns();
        const int64_t prev = std::exchange(g_mouse.last_frame, now);
        refresh_locked();
        if (!g_connected) return;
        for (const int c : g_mouse.cursor) {  // the first one the active set and layers bind
            const auto axis = g_eval.analog(c);
            if (!axis.bound) continue;
            if (prev && (axis.x || axis.y)) {
                // Pixel deltas per input frame. Cap the step after a pause and slow small stick motions.
                const float dt = std::clamp((now - prev) * 1.0e-9f, 0.0f, 0.075f);
                const float speed = get_display_config().height * (0.18f + 0.95f * std::hypot(axis.x, axis.y)) * dt;
                dx = g_mouse.dx = axis.x * speed;
                dy = g_mouse.dy = -axis.y * speed;
            }
            break;
        }
        // In such a set both triggers are the mouse button; in the others the layout gives them actions of their own.
        if (has(g_mouse.click_sets, g_eval.active_set())) {
            const auto pad = current_virtual_gamepad_state();
            press = pad.lt >= si::kTriggerEdge || pad.rt >= si::kTriggerEdge;
        }
        change = press != g_mouse.pressed;
        g_mouse.pressed = press;
    }
    if (dx || dy) push_mouse_move_relative(dx, dy);
    if (change) push_mouse_button(kMouseLeft, press);
}
bool in_wait_for_data(void*, bool, uint32_t) { return true; }
bool in_new_data(void*) { return true; }
int32_t in_controllers(void*, uint64_t* out) {
    std::lock_guard lock(g_mtx);
    refresh_locked();
    if (!g_connected || !out) return 0;
    out[0] = kController;
    return 1;
}
void in_enable_device_callbacks(void*) {}
void in_enable_event_callbacks(void*, void*) {}
uint64_t in_set_handle(void*, const char* name) {
    std::lock_guard lock(g_mtx);
    return name ? handle_of_index(g_layout.set_index(name)) : 0;
}
void in_activate_set(void*, uint64_t pad, uint64_t set) {
    if (!is_pad(pad)) return;
    std::lock_guard lock(g_mtx);
    static int s_logged = 0;
    if (g_eval.activate_set(index_of_handle(set)) && ++s_logged <= 40) {
        MLR_LOGI(kTag, "Steam Input: action set '%s'", g_layout.sets[g_eval.active_set()].name.c_str());
    }
}
uint64_t in_current_set(void*, uint64_t pad) {
    std::lock_guard lock(g_mtx);
    return is_pad(pad) ? handle_of_index(g_eval.active_set()) : 0;
}
void in_activate_layer(void*, uint64_t pad, uint64_t layer) {
    std::lock_guard lock(g_mtx);
    if (is_pad(pad)) g_eval.activate_layer(index_of_handle(layer));
}
void in_deactivate_layer(void*, uint64_t pad, uint64_t layer) {
    std::lock_guard lock(g_mtx);
    if (is_pad(pad)) g_eval.deactivate_layer(index_of_handle(layer));
}
void in_deactivate_layers(void*, uint64_t pad) {
    std::lock_guard lock(g_mtx);
    if (is_pad(pad)) g_eval.deactivate_layers();
}
int32_t in_active_layers(void*, uint64_t pad, uint64_t* out) {
    std::lock_guard lock(g_mtx);
    if (!is_pad(pad) || !out) return 0;
    int n = 0;
    for (const int l : g_eval.layers()) {
        if (n < kMaxLayers) out[n++] = handle_of_index(l);
    }
    return n;
}
uint64_t in_digital_handle(void*, const char* name) {
    std::lock_guard lock(g_mtx);
    return name ? handle_of_index(si::Layout::index_of(g_layout.digital, name)) : 0;
}
DigitalData in_digital(void*, uint64_t pad, uint64_t action) {
    std::lock_guard lock(g_mtx);
    refresh_locked();
    if (!g_connected || !is_pad(pad)) return {};
    const int i = index_of_handle(action);
    const si::DigitalValue v = g_eval.digital(i);
    if (i >= 0 && i < static_cast<int>(g_was_down.size()) && g_was_down[i] != static_cast<uint8_t>(v.down)) {
        g_was_down[i] = v.down;
        if (v.down && g_logged < kLoggedPresses) {
            ++g_logged;
            MLR_LOGI(kTag, "Steam Input: the game reads '%s' down (set '%s')%s", g_layout.digital[i].c_str(),
                     g_layout.sets[g_eval.active_set()].name.c_str(), g_logged == kLoggedPresses ? "; no more of these lines" : "");
        }
    }
    return {v.down, v.bound};
}
int32_t in_digital_origins(void*, uint64_t, uint64_t set, uint64_t action, int32_t* out) {
    std::lock_guard lock(g_mtx);
    return out ? g_eval.digital_origins(index_of_handle(set), index_of_handle(action), out, kMaxOrigins) : 0;
}
const char* in_digital_name(void*, uint64_t action) {
    std::lock_guard lock(g_mtx);
    const int i = index_of_handle(action);
    return i >= 0 && i < static_cast<int>(g_layout.digital.size()) ? g_layout.digital[i].c_str() : "";
}
uint64_t in_analog_handle(void*, const char* name) {
    std::lock_guard lock(g_mtx);
    return name ? handle_of_index(si::Layout::index_of(g_layout.analog, name)) : 0;
}
AnalogData in_analog(void*, uint64_t pad, uint64_t action) {
    std::lock_guard lock(g_mtx);
    refresh_locked();
    if (!g_connected || !is_pad(pad)) return {};
    const int i = index_of_handle(action);
    si::AnalogValue v = g_eval.analog(i);
    if (v.bound && has(g_mouse.screen_y, i)) v.y = -v.y;
    if (v.bound && has(g_mouse.cursor, i)) {
        v.mode = si::kModeAbsoluteMouse;
        v.x = g_mouse.dx;
        v.y = g_mouse.dy;
    }
    return {v.mode, v.x, v.y, v.bound};
}
int32_t in_analog_origins(void*, uint64_t, uint64_t set, uint64_t action, int32_t* out) {
    std::lock_guard lock(g_mtx);
    return out ? g_eval.analog_origins(index_of_handle(set), index_of_handle(action), out, kMaxOrigins) : 0;
}
// Steam's own button pictures: there are none here. A game that has pictures of its own for an Xbox pad uses those.
const char* in_glyph_png(void*, int32_t, int32_t, uint32_t) { return ""; }
const char* in_glyph_svg(void*, int32_t, uint32_t) { return ""; }
const char* in_glyph(void*, int32_t) { return ""; }
const char* in_origin_name(void*, int32_t origin) {
    static constexpr const char* kNames[] = {
        "A Button", "B Button", "X Button", "Y Button", "Left Bumper", "Right Bumper", "Menu Button", "View Button",
        "Left Trigger Pull", "Left Trigger Click", "Right Trigger Pull", "Right Trigger Click", "Left Stick Move",
        "Left Stick Click", "Left Stick Up", "Left Stick Down", "Left Stick Left", "Left Stick Right", "Right Stick Move",
        "Right Stick Click", "Right Stick Up", "Right Stick Down", "Right Stick Left", "Right Stick Right", "D-Pad Up",
        "D-Pad Down", "D-Pad Left", "D-Pad Right", "D-Pad Move"};
    static_assert(std::size(kNames) == si::kOriginLast - si::kOriginFirst + 1);
    return origin >= si::kOriginFirst && origin <= si::kOriginLast ? kNames[origin - si::kOriginFirst] : "";
}
const char* in_analog_name(void*, uint64_t action) {
    std::lock_guard lock(g_mtx);
    const int i = index_of_handle(action);
    return i >= 0 && i < static_cast<int>(g_layout.analog.size()) ? g_layout.analog[i].c_str() : "";
}
void in_stop_momentum(void*, uint64_t, uint64_t) {}
MotionData in_motion(void*, uint64_t) { return {}; }
void rumble(uint32_t left, uint32_t right) {
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) {
        MLR_LOGI(kTag, "Steam Input: rumble %u / %u -> %s", left, right, haptics_sink() ? "the rumble motors" : "nothing can vibrate");
    }
    const int l = static_cast<int>(left >> 8), r = static_cast<int>(right >> 8);
    if (HapticsSink sink = haptics_sink()) sink(l, r, (l || r) ? 1500 : 0);
}
void in_vibration(void*, uint64_t pad, uint32_t left, uint32_t right) {
    if (is_pad(pad)) rumble(left & 0xFFFF, right & 0xFFFF);
}
void in_vibration_ex(void*, uint64_t pad, uint32_t left, uint32_t right, uint32_t, uint32_t) {
    if (is_pad(pad)) rumble(left & 0xFFFF, right & 0xFFFF);
}
void in_simple_haptic(void*, uint64_t, int32_t, uint32_t, int32_t, uint32_t, int32_t) {}
void in_led(void*, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
void in_legacy_pulse(void*, uint64_t, int32_t, uint32_t) {}
void in_legacy_pulses(void*, uint64_t, int32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
bool in_binding_panel(void*, uint64_t) { return false; }  // Steam's overlay
int32_t in_type(void*, uint64_t pad) { return is_pad(pad) ? kTypeXboxOne : 0; }
uint64_t in_pad_of_index(void*, int32_t index) {
    std::lock_guard lock(g_mtx);
    return index == 0 && g_connected ? kController : 0;
}
int32_t in_index_of_pad(void*, uint64_t pad) { return pad == kController ? 0 : -1; }
// EXboxOrigin follows the XBoxOne block of EInputActionOrigin, in its order.
const char* in_xbox_origin_name(void* self, int32_t o) { return in_origin_name(self, o + si::kOriginFirst); }
const char* in_xbox_glyph(void*, int32_t) { return ""; }
int32_t in_origin_from_xbox(void*, uint64_t, int32_t o) {
    return o >= 0 && o + si::kOriginFirst <= si::kOriginLast ? o + si::kOriginFirst : 0;
}
int32_t in_translate_origin(void*, int32_t, int32_t origin) {
    return origin >= si::kOriginFirst && origin <= si::kOriginLast ? origin : 0;
}
bool in_binding_revision(void*, uint64_t, int32_t* major, int32_t* minor) {
    if (major) *major = 1;
    if (minor) *minor = 0;
    return true;
}
uint32_t in_remote_play(void*, uint64_t) { return 0; }
uint16_t in_session_settings(void*) { return 0; }
void in_dualsense(void*, uint64_t, const void*) {}

struct Method {
    const char* flat;  // the C function of steam_api_flat.h
    void* fn;
};
template <class F>
void* as_ptr(F f) {
    return reinterpret_cast<void*>(f);
}
const Method* methods() {
    static const Method kMethods[kSteamInputMethods] = {
        {"Init", as_ptr(&in_init)},
        {"Shutdown", as_ptr(&in_shutdown)},
        {"SetInputActionManifestFilePath", as_ptr(&in_set_manifest)},
        {"RunFrame", as_ptr(&in_run_frame)},
        {"BWaitForData", as_ptr(&in_wait_for_data)},
        {"BNewDataAvailable", as_ptr(&in_new_data)},
        {"GetConnectedControllers", as_ptr(&in_controllers)},
        {"EnableDeviceCallbacks", as_ptr(&in_enable_device_callbacks)},
        {"EnableActionEventCallbacks", as_ptr(&in_enable_event_callbacks)},
        {"GetActionSetHandle", as_ptr(&in_set_handle)},
        {"ActivateActionSet", as_ptr(&in_activate_set)},
        {"GetCurrentActionSet", as_ptr(&in_current_set)},
        {"ActivateActionSetLayer", as_ptr(&in_activate_layer)},
        {"DeactivateActionSetLayer", as_ptr(&in_deactivate_layer)},
        {"DeactivateAllActionSetLayers", as_ptr(&in_deactivate_layers)},
        {"GetActiveActionSetLayers", as_ptr(&in_active_layers)},
        {"GetDigitalActionHandle", as_ptr(&in_digital_handle)},
        {"GetDigitalActionData", as_ptr(&in_digital)},
        {"GetDigitalActionOrigins", as_ptr(&in_digital_origins)},
        {"GetStringForDigitalActionName", as_ptr(&in_digital_name)},
        {"GetAnalogActionHandle", as_ptr(&in_analog_handle)},
        {"GetAnalogActionData", as_ptr(&in_analog)},
        {"GetAnalogActionOrigins", as_ptr(&in_analog_origins)},
        {"GetGlyphPNGForActionOrigin", as_ptr(&in_glyph_png)},
        {"GetGlyphSVGForActionOrigin", as_ptr(&in_glyph_svg)},
        {"GetGlyphForActionOrigin_Legacy", as_ptr(&in_glyph)},
        {"GetStringForActionOrigin", as_ptr(&in_origin_name)},
        {"GetStringForAnalogActionName", as_ptr(&in_analog_name)},
        {"StopAnalogActionMomentum", as_ptr(&in_stop_momentum)},
        {"GetMotionData", as_ptr(&in_motion)},
        {"TriggerVibration", as_ptr(&in_vibration)},
        {"TriggerVibrationExtended", as_ptr(&in_vibration_ex)},
        {"TriggerSimpleHapticEvent", as_ptr(&in_simple_haptic)},
        {"SetLEDColor", as_ptr(&in_led)},
        {"Legacy_TriggerHapticPulse", as_ptr(&in_legacy_pulse)},
        {"Legacy_TriggerRepeatedHapticPulse", as_ptr(&in_legacy_pulses)},
        {"ShowBindingPanel", as_ptr(&in_binding_panel)},
        {"GetInputTypeForHandle", as_ptr(&in_type)},
        {"GetControllerForGamepadIndex", as_ptr(&in_pad_of_index)},
        {"GetGamepadIndexForController", as_ptr(&in_index_of_pad)},
        {"GetStringForXboxOrigin", as_ptr(&in_xbox_origin_name)},
        {"GetGlyphForXboxOrigin", as_ptr(&in_xbox_glyph)},
        {"GetActionOriginFromXboxOrigin", as_ptr(&in_origin_from_xbox)},
        {"TranslateActionOrigin", as_ptr(&in_translate_origin)},
        {"GetDeviceBindingRevision", as_ptr(&in_binding_revision)},
        {"GetRemotePlaySessionID", as_ptr(&in_remote_play)},
        {"GetSessionInputConfigurationSettings", as_ptr(&in_session_settings)},
        {"SetDualSenseTriggerEffect", as_ptr(&in_dualsense)},
    };
    return kMethods;
}

struct Interface {
    void** vtable;
    uint64_t storage[7];
};
void* g_vtable[kSteamInputMethods];
Interface g_interface;

// CCallbackBase (steam_api_common.h): the vtable (slot 0: Run(void* data)), a byte of flags, the callback's number.
constexpr size_t kFlagsAt = 8, kNumberAt = 12;
constexpr uint8_t kFlagRegistered = 0x01;
void call_back(void* object, void* data) {
    void** vt = *static_cast<void***>(object);
    if (vt && vt[0]) reinterpret_cast<void (*)(void*, void*)>(vt[0])(object, data);
}

}  // namespace

void set_steam_input_defaults(SteamInputDefaults defaults) {
    std::lock_guard lock(g_mtx);
    g_defaults = std::move(defaults);
}

void* steam_input_interface(const char* version) {
    if (!version || std::strcmp(version, "SteamInput006") != 0) return nullptr;
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        for (int i = 0; i < kSteamInputMethods; ++i) g_vtable[i] = methods()[i].fn;
        g_interface.vtable = g_vtable;
        MLR_LOGI(kTag, "Steam Input: the game asked for SteamInput006; the launcher's pad answers as an Xbox One pad");
    });
    return &g_interface;
}

SteamInputExport steam_input_export(int i) { return {methods()[i].flat, methods()[i].fn}; }

bool steam_input_register_callback(void* object, int id) {
    if (!object || id < kNoticeConnected || id > kNoticeLast) return false;
    auto* bytes = static_cast<uint8_t*>(object);
    bytes[kFlagsAt] |= kFlagRegistered;
    std::memcpy(bytes + kNumberAt, &id, 4);
    std::lock_guard lock(g_mtx);
    g_callbacks.push_back({object, id});
    return true;
}
void steam_input_unregister_callback(void* object) {
    std::lock_guard lock(g_mtx);
    const auto it = std::remove_if(g_callbacks.begin(), g_callbacks.end(), [&](const Callback& c) { return c.object == object; });
    if (it == g_callbacks.end()) return;
    g_callbacks.erase(it, g_callbacks.end());
    static_cast<uint8_t*>(object)[kFlagsAt] &= static_cast<uint8_t>(~kFlagRegistered);
}

void steam_input_run_callbacks() {
    std::vector<Callback> due;
    {
        std::lock_guard lock(g_mtx);
        static bool s_connection_told = false;
        refresh_locked();
        int id = 0;
        if (g_connected && !s_connection_told) {
            s_connection_told = true;
            id = kNoticeConnected;
        } else if (g_connected && !g_layout_told && now_ns() - g_connected_ns >= kLayoutDelayNs) {
            g_layout_told = true;
            id = kNoticeLayout;
        }
        if (id == 0) return;
        for (const Callback& c : g_callbacks) {
            if (c.id == id) due.push_back(c);
        }
        MLR_LOGI(kTag, "Steam Input: the game is told %s (%zu listeners)",
                 id == kNoticeConnected ? "that the pad is connected" : "that its layout is loaded", due.size());
    }
    for (const Callback& c : due) {
        alignas(8) uint8_t data[64] = {};
        if (c.id == kNoticeConnected) {
            std::memcpy(data, &kController, 8);  // SteamInputDeviceConnected_t
        } else {  // SteamInputConfigurationLoaded_t (pack 4): app id, the pad, the layout's author, its revision, two flags
            const uint32_t major = 1;
            const char* id = std::getenv("SteamAppId");
            const uint32_t app = id ? static_cast<uint32_t>(std::strtoul(id, nullptr, 10)) : 0;
            std::memcpy(data, &app, 4);
            std::memcpy(data + 4, &kController, 8);
            std::memcpy(data + 20, &major, 4);
            data[28] = 1;  // m_bUsesSteamInputAPI
        }
        call_back(c.object, data);
    }
}

}  // namespace machlator::frameworks
