// NBA 2K Arcade Edition (2K, one program a year since NBA 2K21): what the runtime does for these games by itself.
//
// The game keeps its objects, with their locks and counters, in one Shared MTLBuffer of 64 MiB: ordinary memory on a Mac,
// but memory past the CPU's caches on Samsung's Xclipse and on most Mali chips, where a frame then took three to four times
// as long (issue 193). There the buffer becomes ordinary memory for the CPU (MACHLATOR_CPU_COPY,
// graphics/metal/metal_runtime_buffer_mirrors.inl). No shader of the game writes into it: its frames have no compute work,
// and what it reads back goes to buffers of their own (22 logs of NBA 2K26 and 10 of NBA 2K23).
//
// A variable the player has set stays as it is: its box is in Debug > Runtime switches.

#include <strings.h>

#include <cstdlib>
#include <string>

#include "../../game/game_profile.hpp"
#include "../../game/game_runner.hpp"

namespace machlator::profiles::nba2k {
namespace {

constexpr char kBundles[] = "com.2ksports.nba2k";  // ...26arcadeedition, ...23arcade

class Nba2kProfile final : public game::GameProfile {
public:
    const char* id() const override { return "nba2k"; }
    const char* bundle_id() const override { return "com.2ksports.nba2k26arcadeedition"; }
    bool is_bundle(const std::string& id) const override { return ::strncasecmp(id.c_str(), kBundles, sizeof(kBundles) - 1) == 0; }
    // Each year's game hears its own.
    const char* reported_bundle_id() const override { return ""; }
    // The games ran without a profile before this one: the core gives them the same as then.
    bool whole_core_set(const game::RunnerConfig&) const override { return true; }
    const char* display_name() const override { return "NBA 2K Arcade Edition"; }
    // Used only when the launcher names no bundle and no executable (it always does).
    const char* bundle_name() const override { return "NBA 2K26 Arcade Edition.app"; }
    const char* executable_name() const override { return "NBA 2K26 Arcade Edition"; }

    void prepare(const game::RunnerConfig&) override {
        ::setenv("MACHLATOR_CPU_COPY", "auto", /*overwrite=*/0);
        ::setenv("MACHLATOR_CPU_COPY_SMALL", "1", /*overwrite=*/0);
    }
};

Nba2kProfile g_profile;
const game::ProfileRegistration g_registration{&g_profile};

}  // namespace
}  // namespace machlator::profiles::nba2k
