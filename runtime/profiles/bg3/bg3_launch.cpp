// Baldur's Gate 3 (Larian, Mac build): the game opens its own launcher, an AppKit window, unless the NoLauncher user
// default is set (-[AppDelegate applicationDidFinishLaunching:] reads objectForKey:@"NoLauncher"). Where such windows
// are not shown (frameworks::ui_forms_shown) the launcher cannot be used, so the game is given -NoLauncher YES, the
// argument a Mac player would add, unless it already has it.

#include <unistd.h>

#include <string>

#include "../../core/logger.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../game/engine_module.hpp"

namespace machlator::profiles::bg3 {
namespace {

constexpr const char* kTag = "MLR_BG3";

void skip_launcher(game::LaunchArgs& la) {
    if (la.contents_dir.empty() || frameworks::ui_forms_shown()) return;
    if (::access((la.contents_dir + "/MacOS/Baldur's Gate 3").c_str(), F_OK) != 0) return;
    for (const std::string& a : *la.args) {
        if (a == "-NoLauncher") return;
    }
    MLR_LOGI(kTag, "Baldur's Gate 3: its launcher cannot be shown here, started with -NoLauncher YES");
    la.args->push_back("-NoLauncher");
    la.args->push_back("YES");
}

const game::LaunchArgsHookRegistration g_args_registration{&skip_launcher};

}  // namespace
}  // namespace machlator::profiles::bg3
