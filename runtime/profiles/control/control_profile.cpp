// Control Ultimate Edition (Remedy, Northlight engine): the game runs on the core alone. The profile only keeps the button
// presses that the game loses in the menus opened from its world (control_menu_keys.hpp says why).

#include <cstdint>
#include <iterator>
#include <string>

#include "../../core/logger.hpp"
#include "../../game/call_redirect.hpp"
#include "../../game/game_profile.hpp"
#include "../../loader/macho_mapper.hpp"
#include "control_menu_keys.hpp"

namespace machlator::profiles::control {
namespace {

constexpr const char* kTag = "MLR_CONTROL";

using UpdateFn = void (*)(uint8_t* manager, bool menu);
using PictureFn = bool (*)(void* renderer, bool a, bool b);

// Set before the program runs; from then on only the game's main thread comes here.
UpdateFn g_update = nullptr;
PictureFn g_picture = nullptr;
uint8_t* const* g_manager = nullptr;
KeptEvents g_events;
uint64_t g_kept = 0;

std::string event_name(size_t i) {
    static constexpr const char* kNames[] = {"Select", "Cancel", "Start", "Back", "NavigateLeft", "NavigateRight",
                                             "NavigateUp", "NavigateDown", "Next", "Prev", "X", "Y", "Options", "LB", "RB"};
    static constexpr const char* kKinds[] = {"", " down", " up"};
    const size_t key = i % g_events.lists().keys;
    return (key < std::size(kNames) ? std::string(kNames[key]) : "key " + std::to_string(key)) + kKinds[i / g_events.lists().keys];
}

void update(uint8_t* manager, bool menu) {
    g_update(manager, menu);
    if (manager) g_events.updated(manager);
}

bool picture(void* renderer, bool a, bool b) {
    if (!g_picture(renderer, a, b)) return false;
    uint8_t* const manager = *g_manager;
    if (!manager) {
        g_events.forget();
    } else if (g_events.picture(manager)) {
        ++g_kept;
        // The first ones one by one, then a line per hundred: a log shows that it happens and how often.
        if (g_kept <= 30 || g_kept % 100 == 0) {
            std::string which;
            for (size_t i = 0; i < g_events.lists().bytes(); ++i) {
                if (g_events.added(i)) which += (which.empty() ? "" : ", ") + event_name(i);
            }
            MLR_LOGI(kTag, "Menu event of a pass without a picture kept for this one (#%llu): %s",
                     static_cast<unsigned long long>(g_kept), which.c_str());
        }
    }
    return true;
}

void keep_menu_events(const loader::LoadedImage& img) {
    const loader::ParsedSection* text = img.parsed.find_section("__TEXT", "__text");
    const auto* code = text ? static_cast<const uint32_t*>(img.vm_to_host(text->addr)) : nullptr;
    if (!code) return;
    const Places places = find_places(code, text->size / 4, reinterpret_cast<uint64_t>(code));
    if (!places.missing.empty()) {
        MLR_LOGW(kTag, "Another build of the game (not found: %s): it runs unchanged and may lose presses in the menus opened "
                 "from its world while it draws fewer than 60 pictures a second", places.missing.c_str());
        const size_t turn = places.update ? static_cast<size_t>((places.update - reinterpret_cast<uint64_t>(code)) / 4) : SIZE_MAX;
        for (const std::string& line : looks_like_them(code, text->size / 4, reinterpret_cast<uint64_t>(code), places.manager, turn)) {
            MLR_LOGI(kTag, "%s", line.c_str());
        }
        return;
    }
    g_update = reinterpret_cast<UpdateFn>(places.update);
    g_picture = reinterpret_cast<PictureFn>(places.picture);
    g_manager = reinterpret_cast<uint8_t* const*>(places.manager);
    g_events = KeptEvents(places.lists);
    const game::CallRedirect calls[] = {
        {"the key manager's turn", places.update_call, reinterpret_cast<void*>(&update)},
        {"the start of a picture", places.picture_call, reinterpret_cast<void*>(&picture)},
    };
    if (!game::redirect_calls(img, calls, std::size(calls), "control_menu_events")) return;
    MLR_LOGI(kTag, "Menu events are kept until a picture shows them (key manager's turn +0x%llx, start of a picture +0x%llx, "
             "%zu keys at 0x%zx in %zu lists%s)", static_cast<unsigned long long>(places.update - img.base),
             static_cast<unsigned long long>(places.picture - img.base), places.lists.keys, places.lists.at, places.lists.count,
             places.by_meaning ? "; another build, its places were found by what they do" : "");
}

class ControlProfile final : public game::GameProfile {
public:
    const char* id() const override { return "control"; }
    const char* bundle_id() const override { return "com.remedygames.control-ue"; }
    const char* display_name() const override { return "Control Ultimate Edition"; }
    const char* bundle_name() const override { return "Control Ultimate Edition.app"; }
    const char* executable_name() const override { return "Control Ultimate Edition"; }
    // The game ran without a profile before this one: the core gives it the same as then.
    bool whole_core_set(const game::RunnerConfig&) const override { return true; }

    void patch_image(const game::GameImage& img) override {
        if (img.image) keep_menu_events(*img.image);
    }
};

ControlProfile g_profile;
const game::ProfileRegistration g_registration{&g_profile};

}  // namespace
}  // namespace machlator::profiles::control
