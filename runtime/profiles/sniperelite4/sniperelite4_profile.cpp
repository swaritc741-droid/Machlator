// Sniper Elite 4 (Rebellion, the Asura engine, the Mac build of 2025): what the runtime does for this game by itself.
//
// It makes seven placement heaps of 3.3 GiB altogether, as large as they may ever get, and uses half of them in its menu; its
// textures have memory of their own here besides. With the read files that were never freed this took all of a phone's 12 GB
// (log 0.6.46 230936). So the heaps get memory only where the game has a buffer (MACHLATOR_HEAP_PIECES,
// graphics/metal/metal_runtime_mem_heaps.inl, place_piece).
//
// A variable the player has set stays as it is: its box is in Debug > Runtime switches.

#include <cstdlib>

#include "../../game/game_profile.hpp"
#include "../../game/game_runner.hpp"

namespace machlator::profiles::sniperelite4 {
namespace {

class SniperElite4Profile final : public game::GameProfile {
public:
    const char* id() const override { return "sniperelite4"; }
    const char* bundle_id() const override { return "com.rebellioninteractive.sniperelite4"; }
    // The game ran without a profile before this one: the core gives it the same as then.
    bool whole_core_set(const game::RunnerConfig&) const override { return true; }
    const char* display_name() const override { return "Sniper Elite 4"; }
    const char* bundle_name() const override { return "Sniper Elite 4.app"; }
    const char* executable_name() const override { return "Sniper Elite 4"; }

    void prepare(const game::RunnerConfig&) override { ::setenv("MACHLATOR_HEAP_PIECES", "1", /*overwrite=*/0); }
};

SniperElite4Profile g_profile;
const game::ProfileRegistration g_registration{&g_profile};

}  // namespace
}  // namespace machlator::profiles::sniperelite4
