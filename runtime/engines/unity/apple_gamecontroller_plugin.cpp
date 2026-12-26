// Unity games with Apple's own Game Controller plug-in (GameControllerWrapper.bundle, on the Mac also
// GameControllerWrapperMac.bundle), as Subway Tag and Angry Birds Reloaded have it (issue 123). As with Apple's GameKit
// plug-in (apple_gamekit_plugin.cpp), it is written in Swift, whose library is not here: Subway Tag asked for the connected
// controllers at its start and crashed in the plug-in's first call into Swift.
//
// The plug-in is used through dlsym alone (P/Invoke), so the names it exports are answered here from the runtime's
// GCController: one pad, its buttons and sticks read when the game polls. It has no light, no rumble and no battery to
// tell of. The structures are those of the plug-in's public C interface.
//
// libCloudKitRecordFetcher.dylib (Subway Tag) is Swift over CloudKit: its calls do nothing, there is no iCloud account here.

#include <unistd.h>

#include <cstdint>
#include <cstring>

#include "../../core/logger.hpp"
#include "../../darwin/darwin_abi.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../game/engine_module.hpp"
#include "../../objc/objc_runtime.hpp"

extern "C" uint8_t darwin_dispatch_main_q[256];
extern "C" void darwin_dispatch_async_f(void* queue, void* context, void (*fn)(void*));

namespace machlator::engines::unity {
namespace {

constexpr const char* kTag = "MLR_UNITY";

template <typename R = void*, typename... A>
R msg(const void* obj, const char* sel, A... args) {
    using Fn = R (*)(const void*, objc::SEL, A...);
    return reinterpret_cast<Fn>(&objc::mlr_objc_msgSend)(obj, objc::register_selector(sel), args...);
}

struct ControllerHandle {
    const char* unique_id;
    const char* product_category;
    const char* vendor_name;
    bool attached_to_device;
    bool has_haptics;
    bool has_light;
    bool has_battery;
};
static_assert(sizeof(ControllerHandle) == 32);

struct ConnectedControllers {
    const ControllerHandle* controllers;
    int32_t count;
};

struct ControllerState {
    float home, menu, options;
    float a, b, y, x;
    float right_shoulder, right_trigger, left_shoulder, left_trigger;
    float dpad_x, dpad_y;
    float left_x, left_y, left_button;
    float right_x, right_y, right_button;
    float touchpad_button, touchpad_x, touchpad_y, touchpad_second_x, touchpad_second_y;
    float battery_level;
    int32_t battery_state;
};
static_assert(sizeof(ControllerState) == 104);
constexpr int32_t kBatteryUnknown = -1;

struct SymbolPicture {
    int32_t width, height;
    void* data;
    int32_t length;
};

constexpr ControllerHandle kPad{"machlator-gamepad", "Xbox One", "Xbox Wireless Controller", false, false, false, false};

// The callbacks' copy: the managed side frees the texts of a structure it is given by value.
ControllerHandle pad_for_callback() {
    ControllerHandle h = kPad;
    h.unique_id = ::strdup(h.unique_id);
    h.product_category = ::strdup(h.product_category);
    h.vendor_name = ::strdup(h.vendor_name);
    return h;
}

void* pad() { return msg(msg(objc::lookup_class("GCController"), "controllers"), "firstObject"); }

ConnectedControllers get_connected_controllers() { return pad() ? ConnectedControllers{&kPad, 1} : ConnectedControllers{nullptr, 0}; }

using ConnectionCallback = void (*)(ControllerHandle);

// macOS tells a program of the controllers that were there before it as well, a moment after its start.
void set_connection_handlers(ConnectionCallback connected, ConnectionCallback /*disconnected*/) {
    MLR_LOGI(kTag, "Apple's Game Controller plug-in: the runtime's gamepad is the one controller");
    if (!connected) return;
    darwin_dispatch_async_f(darwin_dispatch_main_q, reinterpret_cast<void*>(connected), +[](void* fn) {
        if (pad()) reinterpret_cast<ConnectionCallback>(fn)(pad_for_callback());
    });
}

ControllerState poll_controller(const char* /*unique_id*/) {
    objc::AutoreleasePoolScope pool;
    ControllerState s{};
    s.battery_state = kBatteryUnknown;
    void* const g = msg(pad(), "extendedGamepad");
    if (!g) return s;
    const auto button = [g](const char* name) { return msg<float>(msg(g, name), "value"); };
    const auto stick = [g](const char* name, float& x, float& y) {
        void* const p = msg(g, name);
        x = msg<float>(msg(p, "xAxis"), "value");
        y = msg<float>(msg(p, "yAxis"), "value");
    };
    s.home = button("buttonHome");
    s.menu = button("buttonMenu");
    s.options = button("buttonOptions");
    s.a = button("buttonA");
    s.b = button("buttonB");
    s.y = button("buttonY");
    s.x = button("buttonX");
    s.right_shoulder = button("rightShoulder");
    s.right_trigger = button("rightTrigger");
    s.left_shoulder = button("leftShoulder");
    s.left_trigger = button("leftTrigger");
    stick("dpad", s.dpad_x, s.dpad_y);
    stick("leftThumbstick", s.left_x, s.left_y);
    s.left_button = button("leftThumbstickButton");
    stick("rightThumbstick", s.right_x, s.right_y);
    s.right_button = button("rightThumbstickButton");
    return s;
}

// No pictures of the buttons (SF Symbols).
SymbolPicture symbol_picture() { return {}; }

void start_discovery(void (*finished)()) {
    if (!finished) return;
    darwin_dispatch_async_f(darwin_dispatch_main_q, reinterpret_cast<void*>(finished), +[](void* fn) { reinterpret_cast<void (*)()>(fn)(); });
}

// Any other call: accepted, 0 is false, no object.
uint64_t nothing() { return 0; }

void* controller_symbol(const char* name, void* real) {
    if (!real || std::strncmp(name, "Unity", 5) == 0) return real;
    const auto is = [name](const char* s) { return std::strcmp(name, s) == 0; };
    if (is("GameControllerWrapper_GetConnectedControllers")) return reinterpret_cast<void*>(&get_connected_controllers);
    if (is("GameControllerWrapper_SetConnectionHandlers")) return reinterpret_cast<void*>(&set_connection_handlers);
    if (is("GameControllerWrapper_PollController")) return reinterpret_cast<void*>(&poll_controller);
    if (is("GameControllerWrapper_GetSymbolForInputName")) return reinterpret_cast<void*>(&symbol_picture);
    if (is("GameControllerWrapper_StartWirelessDiscovery")) return reinterpret_cast<void*>(&start_discovery);
    return reinterpret_cast<void*>(&nothing);
}

void* cloud_fetcher_symbol(const char* name, void* real) {
    return real && std::strncmp(name, "CKRF", 4) == 0 ? reinterpret_cast<void*>(&nothing) : real;
}

void look_for_plugin(game::LaunchArgs& la) {
    if (la.contents_dir.empty()) return;
    const auto has = [&la](const char* name) { return ::access((la.contents_dir + "/PlugIns/" + name).c_str(), F_OK) == 0; };
    for (const char* image : {"GameControllerWrapper", "GameControllerWrapperMac"}) {
        if (!has((std::string(image) + ".bundle").c_str())) continue;
        darwin::set_dlsym_hook(image, &controller_symbol);
        MLR_LOGI(kTag, "Apple's Game Controller plug-in is in this game (Swift, which is not here): the runtime answers its calls");
    }
    if (has("libCloudKitRecordFetcher.dylib")) {
        darwin::set_dlsym_hook("libCloudKitRecordFetcher.dylib", &cloud_fetcher_symbol);
        MLR_LOGI(kTag, "libCloudKitRecordFetcher.dylib is in this game (Swift, which is not here): its calls do nothing");
    }
}

game::LaunchArgsHookRegistration g_registration(&look_for_plugin);

}  // namespace
}  // namespace machlator::engines::unity
