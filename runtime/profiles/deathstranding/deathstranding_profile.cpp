// Death Stranding Director's Cut (505 Games, Decima, the Mac build for Apple chips). It ran on the core alone before this
// profile and still gets the same (whole_core_set, the bundle id its own Info.plist names). What the profile adds is one of
// the runtime's switches, on by itself.
//
// MACHLATOR_QUEUE_AHEAD: the main thread waits in every frame for the culling, which goes to a command queue of its own; in
// the order of -commit it stood behind the whole frame before. In a run on an Adreno 825 with Turnip (log 195350,
// 2026-12-26) the game gave 36 - 38 fps with it, against 30 - 32 in earlier runs at a similar place.
//
// Anisotropic filtering (owner, 2026-12-26): the game asks for up to 4x and its own menu has no such setting. The pass that
// draws the scene takes 6.5 - 7.5 ms there and reads 22 - 25 textures a pixel; how much of that a limit saves is not measured.

#include <strings.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../core/logger.hpp"
#include "../../game/game_profile.hpp"
#include "../../game/game_runner.hpp"
#include "../../graphics/metal/metal_runtime_sampler_limit.hpp"

namespace machlator::profiles::deathstranding {
namespace {

constexpr const char* kTag = "MLR_DS";
constexpr const char* kBundle = "com.505games.deathstranding";
constexpr const char* kQueueAhead = "MACHLATOR_QUEUE_AHEAD";

class DeathStrandingProfile final : public game::GameProfile {
public:
    const char* id() const override { return "deathstranding"; }
    const char* bundle_id() const override { return kBundle; }
    // Any id that begins like that one, as the launcher's question about this game (GameProfiles.isDeathStranding).
    bool is_bundle(const std::string& id) const override { return ::strncasecmp(id.c_str(), kBundle, std::strlen(kBundle)) == 0; }
    const char* reported_bundle_id() const override { return ""; }
    bool whole_core_set(const game::RunnerConfig&) const override { return true; }
    const char* display_name() const override { return "Death Stranding"; }
    // Used only when the launcher names no bundle and no executable (it always does).
    const char* bundle_name() const override { return "DeathStranding.app"; }
    const char* executable_name() const override { return "DeathStranding"; }

    void prepare(const game::RunnerConfig&) override {
        const char* own = std::getenv(kQueueAhead);
        if (own) {
            MLR_LOGI(kTag, "%s=%s: the player's own choice stays", kQueueAhead, own);
            return;
        }
        ::setenv(kQueueAhead, "1", /*overwrite=*/0);
        MLR_LOGI(kTag, "%s is on for this game (Debug > Runtime switches turns it off)", kQueueAhead);
    }

    // The graphics setting: group "scene", "anisotropy" (1 = none, 2 = at most 2x; without it as the game asks).
    bool vars_ready() override { return true; }
    bool var_set(const char* group, const char* name, game::GameVarType, game::GameVarMode mode, float arg) override {
        if (mode != game::GameVarMode::Absolute || !is_anisotropy(group, name)) return false;
        return gfx::metal::set_anisotropy_limit(static_cast<uint32_t>(std::max(arg, 1.0f)));
    }
    bool var_reset(const char* group, const char* name) override {
        return is_anisotropy(group, name) && gfx::metal::set_anisotropy_limit(gfx::metal::kAnisotropyAsAsked);
    }

private:
    static bool is_anisotropy(const char* group, const char* name) {
        return std::strcmp(group, "scene") == 0 && std::strcmp(name, "anisotropy") == 0;
    }
};

DeathStrandingProfile g_profile;
const game::ProfileRegistration g_registration{&g_profile};

}  // namespace
}  // namespace machlator::profiles::deathstranding
