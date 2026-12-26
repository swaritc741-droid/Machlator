// Cronos: The New Dawn (Bloober Team, Unreal Engine 5.6.1, the Mac build of 2025): the runtime's switches this game runs
// faster with. The code behind each is the runtime's own and serves any game; here is only which of them this one gets by
// itself. They were chosen and measured by a contributor (pull request 143) on one device, an AYN Odin 3 (Snapdragon 8
// Elite, Adreno 830, 16 GB) with Turnip, at 720p. With Qualcomm's driver nothing is changed, as nobody has measured that.
//
// A variable the player has set stays as it is: every one has its box in Debug > Runtime switches.

#include <strings.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <string>

#include "../../core/device_info.hpp"
#include "../../core/logger.hpp"
#include "../../game/engine_module.hpp"
#include "../../game/game_profile.hpp"
#include "../../game/game_runner.hpp"

namespace machlator::profiles::cronos {
namespace {

constexpr const char* kTag = "MLR_CRONOS";
constexpr const char* kProgram = "Cronos-Mac-Shipping";

uint64_t memory_mib() {
    const long pages = ::sysconf(_SC_PHYS_PAGES), size = ::sysconf(_SC_PAGESIZE);
    return pages > 0 && size > 0 ? static_cast<uint64_t>(pages) * static_cast<uint64_t>(size) >> 20 : 0;
}

class CronosProfile final : public game::GameProfile {
public:
    const char* id() const override { return "cronos"; }
    const char* bundle_id() const override { return "com.bloober.Cronos"; }
    const char* display_name() const override { return "Cronos: The New Dawn"; }
    const char* bundle_name() const override { return "Cronos.app"; }
    const char* executable_name() const override { return kProgram; }
    bool whole_core_set(const game::RunnerConfig&) const override { return true; }

    void prepare(const game::RunnerConfig& cfg) override {
        turnip_ = game::is_turnip_driver(cfg);
        if (!turnip_) return;
        const auto by_default = [](const char* name, const char* value) { ::setenv(name, value, /*overwrite=*/0); };
        by_default("MACHLATOR_VIS_MARK", "2");       // the engine only asks whether anything of a box was seen
        by_default("MACHLATOR_DRAW_MERGE", "1");     // the slices of its fog
        by_default("MACHLATOR_KEEP_MEMORY", "1");    // it makes and frees large textures all the time
        // The GPU waits for the CPU here. How far the measured device went in heat (2) is for one with a fan like it.
        by_default("MACHLATOR_CLOCK_STARVED", ::strcasecmp(device::info().manufacturer.c_str(), "AYN") == 0 ? "2" : "1");
        // A heap made ahead is 256 MiB and more that nothing uses yet.
        const uint64_t memory = memory_mib();
        if (memory >= 14 * 1024) by_default("MACHLATOR_HEAP_RESERVE", "1");
        // The way around a mistake of Turnip's costs time in every pixel shader; the contributor's runs did without it.
        by_default("MACHLATOR_TURNIP_HELPER_TEX", "0");
        // Far shadow cascades are kept between frames. A line of the player's for the same variable comes first and wins.
        const char* cvars = std::getenv("MACHLATOR_UE_PROFILE_CVARS");
        ::setenv("MACHLATOR_UE_PROFILE_CVARS", ((cvars ? std::string(cvars) + "\n" : std::string()) + "r.Shadow.CSMCaching=1").c_str(), 1);
        MLR_LOGI(kTag, "Turnip: this game's switches are on where the player set nothing (%llu MiB of memory)",
                 static_cast<unsigned long long>(memory));
    }

    // Vulkan runs by now, so the GPU is known, and the game has not drawn yet.
    void image_ready(const game::GameImage&) override {
        // Drawing into 3D textures without the copies was looked at on this GPU alone; on an Adreno 825 it once lost the
        // picture of another game (shadow3d, metal_runtime_rec_render_encoder.inl).
        if (turnip_ && device::gpu_model_code() == 0x830) ::setenv("MACHLATOR_VOLUMES_DIRECT", "1", 0);
    }

private:
    bool turnip_ = false;
};

CronosProfile g_profile;
const game::ProfileRegistration g_registration{&g_profile};

// The Shader Model 5 renderer, the one its shaders were translated and its frame rate was measured with. A renderer the
// player chose (-sm4, -sm5, -sm6) stays.
void add_renderer(game::LaunchArgs& la) {
    if (game::active_profile() != &g_profile) return;
    for (const std::string& a : *la.args) {
        if (a.size() == 4 && ::strncasecmp(a.c_str(), "-sm", 3) == 0) return;
    }
    la.args->push_back("-sm5");
    MLR_LOGI(kTag, "Game argument added: -sm5");
}
const game::LaunchArgsHookRegistration g_args_registration{&add_renderer};

}  // namespace
}  // namespace machlator::profiles::cronos
