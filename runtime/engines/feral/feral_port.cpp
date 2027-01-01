// Games Feral Interactive brought to the Mac (Rise of the Tomb Raider, Deus Ex: Mankind Divided, Sleeping Dogs): Info.plist
// names the game's settings file under FeralRegistryPath.
//
// Before the game such a program opens a window of its own for the options. The window is a web page inside an AppKit
// window, which is not shown here, and the game waits behind it. The programs can start without it: the newer ones take the
// argument "no-feral-options", all of them know the box "do not show this window at start" of that very window, kept in the
// settings file. The options are in the games' own menus too.

#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "../../core/logger.hpp"
#include "../../darwin/darwin_abi.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../game/engine_module.hpp"
#include "../../x86/guest.hpp"
#include "feral_settings.hpp"
#include "glacier_resources.hpp"

namespace machlator::engines::feral {
namespace {

constexpr const char* kTag = "MLR_FERAL";
constexpr const char* kWithout = "no-feral-options";

std::string read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    std::stringstream ss;
    if (f) ss << f.rdbuf();
    return ss.str();
}

// Whether the program knows the argument: its text is in the file.
bool knows(const std::string& program, const std::string& word) {
    std::ifstream f(program, std::ios::binary);
    std::string part(size_t{1} << 20, '\0');
    size_t kept = 0;  // the end of the part before: the word may lie across two
    while (f) {
        f.read(part.data() + kept, static_cast<std::streamsize>(part.size() - kept));
        const size_t have = kept + static_cast<size_t>(f.gcount());
        if (std::string_view(part.data(), have).find(word) != std::string_view::npos) return true;
        kept = std::min(word.size(), have);
        std::copy_n(part.data() + have - kept, kept, part.data());
    }
    return false;
}

// Written beside it and put in its place: a process killed meanwhile leaves the old file.
bool write_whole(const std::string& path, const std::string& text) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    const std::string beside = path + ".mlr_tmp";
    FILE* const f = std::fopen(beside.c_str(), "wb");
    if (!f) return false;
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    return (std::fclose(f) == 0 && ok && std::rename(beside.c_str(), path.c_str()) == 0) || (::unlink(beside.c_str()), false);
}

bool read_memory(void* to, uint64_t from, size_t n) {  // through the kernel: what is gone meanwhile is an error, no fault
    const iovec here{to, n}, there{reinterpret_cast<void*>(from), n};
    return ::process_vm_readv(::getpid(), &here, 1, &there, 1, 0) == static_cast<ssize_t>(n);
}

// Deus Ex: Mankind Divided ends itself with this exception when its scene did not load, and says nothing about the reason. The
// scene's object is in the throwing function's rbx.
void on_throw(void*, const char* type) {
    if (std::strcmp(type, "15zhalt_exception") != 0) return;
    x86::Registers r;
    if (!x86::caller_registers(r)) return MLR_LOGW(kTag, "The scene did not load; the program's registers are not known here");
    for (const std::string& line : scene_that_failed(&read_memory, r.gpr[3])) MLR_LOGW(kTag, "The scene did not load: %s", line.c_str());
}

void start_without_options(game::LaunchArgs& la) {
    if (la.contents_dir.empty()) return;
    const std::string plist = read_file(la.contents_dir + "/Info.plist");
    const std::string settings = frameworks::info_plist_string(plist, "FeralRegistryPath");
    if (settings.empty()) return;
    if (x86::active()) darwin::set_throw_observer(&on_throw);
    for (const std::string& a : *la.args) {
        if (a.find("feral-options") != std::string::npos) return;  // the player's own word
    }
    if (knows(la.contents_dir + "/MacOS/" + frameworks::info_plist_string(plist, "CFBundleExecutable"), kWithout)) {
        la.args->push_back(kWithout);
        MLR_LOGI(kTag, "A game of Feral Interactive: started with %s (its options window is a web page, which is not shown here)", kWithout);
        return;
    }
    const char* const home = std::getenv("HOME");
    if (!home) return;
    const std::string path = std::string(home) + "/Library/Application Support/" + settings;
    std::string text = read_file(path);
    if (text.empty()) {
        // "<folder>/<game>/Preferences Data"; in the registry the game stands under its maker's name.
        const std::filesystem::path place(settings);
        const bool sleeping_dogs = frameworks::info_plist_string(plist, "CFBundleIdentifier") == "com.feralinteractive.sleepingdogs";
        text = empty_settings(sleeping_dogs ? "United Front Games" : place.begin()->string(), place.parent_path().filename().string());
        // The game's first settings (Contents/Resources/specifications.xml) are put in once, and noted by their name. They would
        // take the place of the size below: noted as put in, with the one other value they bring, the level of the graphics.
        if (sleeping_dogs) set_number(text, "SettingsClass1GB", 1) && set_number(text, "DefaultGraphicsLevel", 2);
    }
    const std::string before = text;
    const frameworks::DisplayConfig screen = frameworks::get_display_config();
    const bool ok = without_options_window(text, static_cast<int>(screen.width), static_cast<int>(screen.height)) &&
                    (text == before || write_whole(path, text));
    MLR_LOGI(kTag, "A game of Feral Interactive: its options window (a web page, which is not shown here) %s",
             ok ? "is switched off in its settings, the size of the picture there is the screen's"
                : "could not be switched off: the settings file is not what was expected");
}

game::LaunchArgsHookRegistration g_registration(&start_without_options);

}  // namespace
}  // namespace machlator::engines::feral
