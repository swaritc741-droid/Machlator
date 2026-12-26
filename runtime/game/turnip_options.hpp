#pragma once

#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

namespace machlator::game {

struct TurnipOptions {
    std::string debug, autotune, ir3;
    bool trace_passes = false;
    bool forced_by_runtime = false;
};

// A dedicated launcher field wins over the launch script or the player's environment.
// Resolve all three before choosing either shader cache or starting the Vulkan loader.
inline TurnipOptions turnip_options(std::string_view debug, std::string_view autotune, std::string_view ir3,
                                    bool turnip, bool driver_choice) {
    auto pick = [turnip](std::string_view value, const char* key) -> std::string {
        if (turnip && value.empty()) {
            if (const char* env = std::getenv(key)) return env;
        }
        return std::string(value);
    };
    TurnipOptions out{pick(debug, "TU_DEBUG"), pick(autotune, "TU_AUTOTUNE_ALGO"), pick(ir3, "IR3_SHADER_DEBUG")};
    // The launcher names the games that flicker with the compiler's preamble (GameProfiles.flickersWithPreamble). Here, before
    // the cache names are made from the option; the player's own choice stays.
    if (const char* off = std::getenv("MACHLATOR_TURNIP_NOPREAMBLE");
        turnip && out.ir3.empty() && off && std::strcmp(off, "1") == 0) {
        out.ir3 = "nopreamble";
    }
    bool forced = false;
    std::string_view flags = out.debug;
    while (!flags.empty()) {
        const auto end = flags.find_first_of(",: ");
        const auto flag = flags.substr(0, end);
        if (flag == "perf") out.trace_passes = true;
        if (flag == "gmem" || flag == "sysmem") forced = true;
        if (end == std::string_view::npos) break;
        flags.remove_prefix(end + 1);
    }
    // sysmem overrides the autotuner, even with an explicit TU_AUTOTUNE_ALGO.
    if (turnip && !forced && out.autotune.empty() && !driver_choice) {
        if (!out.debug.empty()) out.debug += ',';
        out.debug += "sysmem";
        out.forced_by_runtime = true;
    }
    return out;
}

}  // namespace machlator::game
