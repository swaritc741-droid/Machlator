#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace machlator::engines::nxnative {

// Apps packed by nxnative (github.com/seedds/nxnative, MIT): <Game>.app holds a small shell, Contents/MacOS/<name>, and
// the game's program beside it, Contents/MacOS/dmhost. On a Mac the shell shows a settings window (SwiftUI), puts the
// game's settings and folders into environment variables and runs dmhost as a child process. Neither SwiftUI nor a second
// process exists here, so the runtime does the shell's preparation itself and starts dmhost at once. Written after the
// shell's documented order: the launch environment, the player's env.txt, the app's env.txt, the defaults of
// launcher.json, then the folders.
//
// Plain file reading and string work, no Android or game state: tested on the PC
// (tests/test_loader/run_nxnative_launch_test.py).

struct LaunchPlan {
    bool ok = false;
    std::string why;      // when !ok: what is missing, for the log
    std::string name;     // CFBundleName
    std::string title;    // DMTitleID
    std::string program;  // .../Contents/MacOS/dmhost
    std::vector<std::string> argv;
    std::string cwd;      // the game's folder in Application Support
    std::vector<std::string> folders;  // to be made before the start, parents first
    // To be set, in this order. Nothing here replaces a variable the player or the launch script set, except a
    // relative DM_SAVE, which becomes a full path.
    std::vector<std::pair<std::string, std::string>> env;
    // The player chose MetalFX in the game's settings (DM_PRESENT_UPSCALE, DM_UPSCALER), and the runtime's switch does not
    // keep it off (MACHLATOR_METAL4_SCALER=0). Without it the program never hears of a Metal 4 compiler.
    bool metalfx = false;
    // DLSS of a Switch 2 game goes to MetalFX's temporal scaler; without it the program enlarges such a picture bilinearly.
    // Off with MACHLATOR_METAL4_DLSS=0.
    bool dlss = true;
    size_t from_files = 0, from_defaults = 0;  // how many of them the env files and launcher.json gave
};

// A program of such an app: dmhost beside the shell and the app's Contents/Resources/dm. The shell or dmhost itself: the
// launcher offers every program of an app, and dmhost started without the preparation only says how it is used and ends
// (Mario Kart 8, 0.5.62).
bool is_shell(const std::string& exe_path);

// `contents`: the app's Contents folder. `home`: the game's HOME. `get`: the environment, null for a variable not set.
LaunchPlan plan_launch(const std::string& contents, const std::string& home,
                       const std::function<const char*(const char*)>& get);

// "env" / "default" of every entry of launcher.json's "settings", in the file's order; empty when it cannot be read.
std::vector<std::pair<std::string, std::string>> setting_defaults(const std::string& json);

// KEY=VALUE lines, '#' starts a comment line; blanks around the key and at the line's end go.
std::vector<std::pair<std::string, std::string>> env_lines(const std::string& text);

// The table of a game made of several programs: @R@ = Resources, @C@ = Contents, @S@ = the game's own folder.
std::string fill_programs(const std::string& table, const std::string& resources, const std::string& contents,
                          const std::string& support);

}  // namespace machlator::engines::nxnative
