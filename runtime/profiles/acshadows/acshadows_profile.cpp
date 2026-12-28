// Assassin's Creed Shadows (Ubisoft, the Mac build for Apple chips). It ran on the core alone before this profile and still
// gets the same (whole_core_set, the bundle id its own Info.plist names). What the profile adds are the settings of its page.
//
// "ground=4" (start_vars): how finely the ground is split into triangles. The ground took 3.4 ms of a frame of 32 on an
// Adreno 840 (log of 2026-12-26), at any picture size: its triangles are smaller than a pixel at a phone's resolutions.

#include <strings.h>

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>

#include "../../core/logger.hpp"
#include "../../game/game_profile.hpp"
#include "../../game/game_runner.hpp"
#include "../../graphics/metal/metal_runtime_constant_limit.hpp"

namespace machlator::gfx::metal {
void end_long_loops(std::initializer_list<const char*> suspects);  // metal_runtime_mtlfx.inl
}
namespace machlator::profiles::acshadows {
namespace {

constexpr const char* kTag = "MLR_ACS";
constexpr const char* kBundle = "com.ubisoft.assassinscreed.Red";

class AcShadowsProfile final : public game::GameProfile {
public:
    const char* id() const override { return "acshadows"; }
    const char* bundle_id() const override { return "com.ubisoft.assassinscreed.Red.mobile"; }
    // Any id that begins like that one, as the launcher's other questions about this game (GameProfiles.kt).
    bool is_bundle(const std::string& id) const override { return ::strncasecmp(id.c_str(), kBundle, std::strlen(kBundle)) == 0; }
    const char* reported_bundle_id() const override { return ""; }
    bool whole_core_set(const game::RunnerConfig&) const override { return true; }
    const char* display_name() const override { return "Assassin's Creed Shadows"; }
    // Used only when the launcher names no bundle and no executable (it always does).
    const char* bundle_name() const override { return "Assassin's Creed Shadows.app"; }
    const char* executable_name() const override { return "scimitar"; }

    void prepare(const game::RunnerConfig& cfg) override {
        // The lit pixel shaders read the numbers their loops end by from memory. With Qualcomm's driver 891.17 the GPU does not
        // come out of the one of the night sky's stars, nor out of that of a character's eyes (seven runs of seven, 2026-12-26).
        // Which part of them it is gets searched for in the game (metal_runtime_loop_search.hpp). Here and not later: the
        // pipelines of earlier runs are built before the game is loaded.
        gfx::metal::end_long_loops({"fs:db87460cfcd9", "fs:2eae2e512524"});
        const int ground = cfg.start_var("ground", 0);
        if (ground < 1 || ground >= 64) return;
        gfx::metal::limit_function_constant("max_tessellation_factor_fc", static_cast<uint32_t>(ground));
        MLR_LOGI(kTag, "The ground's edges are cut into %d parts at the most (the game asks for up to 8)", ground);
    }
};

AcShadowsProfile g_profile;
const game::ProfileRegistration g_registration{&g_profile};

}  // namespace
}  // namespace machlator::profiles::acshadows
