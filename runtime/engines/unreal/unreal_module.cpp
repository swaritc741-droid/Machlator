// The Unreal Engine module (runtime/game/engine_module.hpp): active for a bundle that has Contents/UE4/ (Unreal Engine 4)
// or Contents/UE/ (Unreal Engine 5, which keeps the engine and the project there: Palworld). The Mac layer of UE 5 is
// the one of UE 4 carried on (the same FCocoa* / FMac* classes, the same libSystem, CoreAudio and IOKit calls), so it
// starts from the same shims; what differs is added as it is met in a run's log. The id is "unreal" since 0.4.14 (it was "ue4", the folder runtime/engines/ue4).

#include <dirent.h>
#include <functional>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../../core/logger.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../game/engine_module.hpp"
#include "../../graphics/vulkan/perf_hint.hpp"
#include "../../objc/objc_runtime.hpp"
#include "../../frameworks/darwin_compat_shims.hpp"
#include "unreal_config_dirs.hpp"

namespace machlator::engines::unreal {
namespace {

using namespace machlator::game;

// <dir>/<name> as a directory, the name in any case (the bundle was made for a case-insensitive file system).
bool has_dir_any_case(const std::string& dir, const char* name) {
    DIR* d = opendir(dir.c_str());
    if (!d) return false;
    bool found = false;
    while (dirent* e = readdir(d)) {
        if (strcasecmp(e->d_name, name) != 0) continue;
        struct stat st{};
        found = ::stat((dir + "/" + e->d_name).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        if (found) break;
    }
    closedir(d);
    return found;
}

constexpr const char* kTag = "MLR_UNREAL";

// Replaces a settings file of the game as a whole: written next to it, flushed, renamed over it. A process killed in
// between (the player swipes the app away) leaves the old file, never half of one.
bool write_text_whole(const std::string& path, const std::string& text) {
    const std::string tmp = path + ".mlr_tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    bool ok = f && std::fwrite(text.data(), 1, text.size(), f) == text.size() && std::fflush(f) == 0 && ::fsync(fileno(f)) == 0;
    if (f && std::fclose(f) != 0) ok = false;
    if (ok && std::rename(tmp.c_str(), path.c_str()) == 0) return true;
    MLR_LOGW(kTag, "%s could not be written (%s); the old one stays", path.c_str(), std::strerror(errno));
    ::unlink(tmp.c_str());
    return false;
}

// The window / resolution keys of UGameUserSettings (UE 4 and 5) in <HOME>/Library/Application Support/Epic/<project>/
// Saved/Config/Mac/GameUserSettings.ini. Logged at every start; a size below kMinSize is repaired to the screen the
// game sees. Why: before 0.1.61 -[NSWindow frameRectForContentRect:] answered a zero rect (unimplemented selector),
// Palworld's window became 0 x 0 and the game saved that; from then on it rendered its scene at 8x8 -> 16x16 into the
// 960x540 drawable (0.1.62 log 162337: black screen, "MTLFX: new temporal scaler in=8x8 out=16x16"). The file is the
// game's save data in the runtime's own folder for the game, never a file of the game itself; the original is kept
// as GameUserSettings.ini.mlr_bak.
constexpr int kMinSize = 64;
const char* const kSizeKeys[] = {"ResolutionSizeX", "ResolutionSizeY", "LastUserConfirmedResolutionSizeX",
                                 "LastUserConfirmedResolutionSizeY", "DesiredScreenWidth", "DesiredScreenHeight",
                                 "LastUserConfirmedDesiredScreenWidth", "LastUserConfirmedDesiredScreenHeight"};

void check_user_resolution() {
    const char* home = std::getenv("HOME");
    if (!home) return;
    const std::string epic = std::string(home) + "/Library/Application Support/Epic";
    DIR* d = opendir(epic.c_str());
    if (!d) return;
    std::vector<std::string> projects;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] != '.') projects.emplace_back(e->d_name);
    }
    closedir(d);
    const frameworks::DisplayConfig disp = frameworks::get_display_config();
    const int px_w = static_cast<int>(disp.width * disp.scale_factor);
    const int px_h = static_cast<int>(disp.height * disp.scale_factor);
    for (const auto& p : projects) {
        const std::string path = epic + "/" + p + "/Saved/Config/Mac/GameUserSettings.ini";
        std::ifstream in(path);
        if (!in) continue;
        std::vector<std::string> lines;
        std::string line, seen, repaired;
        bool changed = false;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            for (const char* key : kSizeKeys) {
                const size_t n = std::strlen(key);
                if (line.compare(0, n, key) != 0 || line.size() <= n || line[n] != '=') continue;
                const int v = std::atoi(line.c_str() + n + 1);
                seen += (seen.empty() ? "" : " ") + line;
                if (v > 0 && v < kMinSize) {
                    const bool is_x = key[n - 1] == 'X' || std::strstr(key, "Width") != nullptr;
                    line = std::string(key) + "=" + std::to_string(is_x ? px_w : px_h);
                    repaired += (repaired.empty() ? "" : " ") + line;
                    changed = true;
                }
                break;
            }
            lines.push_back(line);
        }
        in.close();
        MLR_LOGI(kTag, "GameUserSettings (%s): %s", p.c_str(), seen.empty() ? "no window size keys" : seen.c_str());
        // The whole file once per start (Palworld 0.1.64 still rendered 8x8 after the size keys were repaired: some other
        // saved value - window mode, scalability, screen percentage - may hold the size). Small: the game's settings.
        {
            std::string all;
            for (const auto& l : lines) {
                if (l.empty()) continue;
                if (all.size() + l.size() > 6000) { all += " | ..."; break; }
                all += (all.empty() ? "" : " | ") + l;
            }
            MLR_LOGI(kTag, "GameUserSettings (%s), all %zu lines: %s", p.c_str(), lines.size(), all.c_str());
        }
        // The other saved ini files of the project (Engine.ini, Scalability.ini ... may set r.ScreenPercentage):
        // names and sizes, and the lines of the small ones that mention a size, a percentage or a window.
        if (DIR* cd = opendir((epic + "/" + p + "/Saved/Config/Mac").c_str())) {
            while (dirent* e = readdir(cd)) {
                const std::string n = e->d_name;
                if (n.size() < 5 || n.compare(n.size() - 4, 4, ".ini") != 0 || n == "GameUserSettings.ini") continue;
                const std::string fp = epic + "/" + p + "/Saved/Config/Mac/" + n;
                struct stat st{};
                if (::stat(fp.c_str(), &st) != 0) continue;
                std::string hits;
                // 0.2.16: Engine.ini and Scalability.ini whole when small (Palworld's Engine.ini, 4 KB, may carry tweaks
                // of view distance, LOD, foliage or grass that decide how much geometry a frame draws).
                const bool whole = (n == "Engine.ini" || n == "Scalability.ini") && st.st_size <= 16 * 1024;
                if (st.st_size < 256 * 1024) {
                    std::ifstream f(fp);
                    std::string l;
                    while (std::getline(f, l) && hits.size() < (whole ? 16000u : 3000u)) {
                        if (!l.empty() && l.back() == '\r') l.pop_back();
                        if (whole) {
                            std::string lw = l;
                            for (char& ch : lw) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                            const size_t eq = l.find('=');
                            if (eq != std::string::npos && (lw.find("password") != std::string::npos ||
                                                            lw.find("token") != std::string::npos ||
                                                            lw.find("secret") != std::string::npos)) {
                                l = l.substr(0, eq + 1) + "***";  // never a credential in the log
                            }
                            if (!l.empty()) hits += (hits.empty() ? "" : " | ") + l;
                            continue;
                        }
                        std::string low = l;
                        for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                        if (low.find("percent") != std::string::npos || low.find("resolution") != std::string::npos ||
                            low.find("window") != std::string::npos || low.find("screen") != std::string::npos ||
                            low.find("fullscreen") != std::string::npos || low.find("sg.") != std::string::npos) {
                            hits += (hits.empty() ? "" : " | ") + l;
                        }
                    }
                }
                if (whole && hits.size() > 1700) {  // a log line holds 2 KB: the whole file in parts
                    MLR_LOGI(kTag, "Saved config %s/%s: %lld bytes, all lines in %zu parts:", p.c_str(), n.c_str(),
                             static_cast<long long>(st.st_size), (hits.size() + 1699) / 1700);
                    for (size_t o = 0, part = 1; o < hits.size(); o += 1700, ++part) {
                        MLR_LOGI(kTag, "Saved config %s/%s part %zu: %s", p.c_str(), n.c_str(), part,
                                 hits.substr(o, 1700).c_str());
                    }
                    continue;
                }
                MLR_LOGI(kTag, "Saved config %s/%s: %lld bytes%s%s", p.c_str(), n.c_str(), static_cast<long long>(st.st_size),
                         hits.empty() ? "" : ": ", hits.c_str());
            }
            closedir(cd);
        }
        if (!changed) continue;
        {
            std::ifstream src(path, std::ios::binary);
            std::ofstream bak(path + ".mlr_bak", std::ios::binary | std::ios::trunc);
            bak << src.rdbuf();
        }
        std::string text;
        for (const auto& l : lines) text += l + "\n";
        if (!write_text_whole(path, text)) continue;
        MLR_LOGW(kTag, "GameUserSettings (%s): window size below %d px repaired to the screen %dx%d: %s (original kept "
                 "as GameUserSettings.ini.mlr_bak)", p.c_str(), kMinSize, px_w, px_h, repaired.c_str());
    }
}

// The saved settings of UE 4 games that keep them under <HOME>/Library/Preferences/<project>/MacNoEditor/ (Stray,
// Lies of P) instead of the Epic folder above: read only, the lines that set a render size. Why (2026-12-07): Stray
// rendered 1408x792 into a 1280x720 drawable ("MTLFX: new temporal scaler in=1408x792 out=1280x720"), i.e. at 110 %
// screen percentage. The game decides that itself: UHKGameUserSettings::SetScreenPercentage writes r.ScreenPercentage
// from its own saved "ScreenPercentage" (0 = UDeviceProfileManager's r.ScreenPercentage), and MetalFX4UE answers a
// fixed 50..100 % range (UMFXLibrary::GetMetalFXScreenPercentageRange, 0x1008146e0 in Stray 1.5), so nothing the
// runtime reports (drawable size, MetalFX scale limits) chooses 110 %. This line shows the saved value at start.
void log_preferences_settings() {
    const char* home = std::getenv("HOME");
    if (!home) return;
    const std::string prefs = std::string(home) + "/Library/Preferences";
    DIR* d = opendir(prefs.c_str());
    if (!d) return;
    std::vector<std::string> projects;
    while (dirent* e = readdir(d)) {
        if (e->d_name[0] != '.') projects.emplace_back(e->d_name);
    }
    closedir(d);
    for (const auto& p : projects) {
        const std::string dir = prefs + "/" + p + "/MacNoEditor";
        DIR* cd = opendir(dir.c_str());
        if (!cd) continue;
        while (dirent* e = readdir(cd)) {
            const std::string n = e->d_name;
            if (n.size() < 5 || n.compare(n.size() - 4, 4, ".ini") != 0) continue;
            std::ifstream f(dir + "/" + n);
            std::string l, hits;
            size_t lines = 0;
            while (std::getline(f, l) && hits.size() < 3000) {
                ++lines;
                if (!l.empty() && l.back() == '\r') l.pop_back();
                std::string low = l;
                for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (low.find("percent") != std::string::npos || low.find("resolution") != std::string::npos ||
                    low.find("scaling") != std::string::npos || low.find("screen") != std::string::npos ||
                    low.find("fullscreen") != std::string::npos || low.find("sg.") != std::string::npos ||
                    low.find("mfx") != std::string::npos || low.find("dynamicres") != std::string::npos) {
                    hits += (hits.empty() ? "" : " | ") + l;
                }
            }
            MLR_LOGI(kTag, "Saved settings %s/MacNoEditor/%s (%zu lines): %s", p.c_str(), n.c_str(), lines,
                     hits.empty() ? "no render size / screen percentage keys" : hits.c_str());
        }
        closedir(cd);
    }
}

// Console variables for an A/B test (2026-12-07, Palworld: the player is not drawn): the game's shipping build takes
// no -ExecCmds, -DPCVars or -ini: switches (none of those strings is in the binary), but it applies [SystemSettings] of
// its saved Engine.ini (<HOME>/Library/Application Support/Epic/<project>/Saved/Config/Mac/Engine.ini, the runtime's
// own folder for the game, never a file of the game; a UE 4 game's under Library/Preferences: unreal_config_dirs.hpp).
// The lines of <log dir>/machlator_ue_cvars.txt ("r.ForceLOD=0" or
// "r.ForceLOD 0"; '#' comments) are put under [SystemSettings] there at every start; the lines put there last time are
// taken out first (their list: Engine.ini.mlr_cvars), so deleting the file undoes the test. The first original is kept
// as Engine.ini.mlr_bak. Path from MACHLATOR_UE_CVARS (the runner sets it).
// The game's settings in the launcher add theirs (2026-12-15: "Without Nanite" = r.Nanite=0): MACHLATOR_UE_PROFILE_CVARS,
// same lines (jni_bridge nativeSetUeCvars); a name the test file also sets is left to the file.
std::string g_bundle_dir;  // the game's .app, from matches()

void apply_user_cvars() {
    const char* home = std::getenv("HOME");
    const char* src = std::getenv("MACHLATOR_UE_CVARS");
    const char* own = std::getenv("MACHLATOR_UE_PROFILE_CVARS");
    if (!home || (!src && !own)) return;
    std::vector<std::string> wanted, names;
    size_t from_settings = 0;
    auto take = [&](std::string l, const char* from, bool settings) {
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ' || l.back() == '\t')) l.pop_back();
        size_t b = 0;
        while (b < l.size() && (l[b] == ' ' || l[b] == '\t')) ++b;
        l.erase(0, b);
        if (l.empty() || l[0] == '#' || l[0] == ';') return;
        size_t sep = l.find('=');
        if (sep == std::string::npos) sep = l.find_first_of(" \t");
        if (sep == std::string::npos || sep == 0) {
            MLR_LOGW(kTag, "UE cvars: '%s' in %s is not \"name=value\": skipped", l.c_str(), from);
            return;
        }
        std::string name = l.substr(0, sep), value = l.substr(sep + 1);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.pop_back();
        size_t vb = 0;
        while (vb < value.size() && (value[vb] == ' ' || value[vb] == '\t' || value[vb] == '=')) ++vb;
        value.erase(0, vb);
        bool ok = !value.empty();
        for (char c : name) ok = ok && (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_');
        if (!ok) {
            MLR_LOGW(kTag, "UE cvars: '%s' in %s is not \"name=value\": skipped", l.c_str(), from);
            return;
        }
        std::string low = name;
        for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (std::find(names.begin(), names.end(), low) != names.end()) return;  // the test file's line stays
        names.push_back(low);
        wanted.push_back(name + "=" + value);
        if (settings) ++from_settings;
    };
    if (src) {
        if (std::ifstream in{src}) {
            for (std::string l; std::getline(in, l);) take(l, src, false);
        }
    }
    if (own) {
        std::istringstream in{std::string(own)};
        for (std::string l; std::getline(in, l);) take(l, "the game's settings", true);
    }
    if (!src) src = "the game's settings";
    const std::string support = std::string(home) + "/Library/Application Support";
    std::vector<ConfigDir> dirs = saved_config_dirs(home);
    if (dirs.empty() && !wanted.empty()) {
        // A first start: the engine makes the folder when it first saves its settings. Unreal 5's default one,
        // Epic/<project>/Saved/Config/Mac (<project>: the one folder beside Engine under Contents/UE), is made now so
        // that a setting works from the first start. A game that keeps its settings elsewhere (Frostpunk 2) is found
        // there from its second start on; this folder then stays unread.
        namespace fs = std::filesystem;
        std::error_code ec;
        std::vector<std::string> projects;
        const fs::path ue = fs::path(g_bundle_dir) / "Contents" / "UE";
        for (fs::directory_iterator it(ue, ec), end; !g_bundle_dir.empty() && !ec && it != end; it.increment(ec)) {
            const std::string n = it->path().filename().string();
            if (it->is_directory(ec) && strcasecmp(n.c_str(), "Engine") != 0 && n[0] != '.') projects.push_back(n);
        }
        if (projects.size() == 1) {
            const std::string cfg = support + "/Epic/" + projects[0] + "/Saved/Config/Mac";
            fs::create_directories(cfg, ec);
            if (!ec) {
                dirs.push_back({cfg, "Epic/" + projects[0]});
                MLR_LOGI(kTag, "UE cvars: no saved config folder yet; made Unreal's default one, Epic/%s/Saved/Config/Mac",
                         projects[0].c_str());
            }
        }
    }
    if (dirs.empty()) {
        if (!wanted.empty()) MLR_LOGW(kTag, "UE cvars: no saved config folder yet (under %s/Library): start the game once, then again", home);
        return;
    }
    for (const auto& [dir, p] : dirs) {
        struct stat st{};
        const std::string ini = dir + "/Engine.ini", list = ini + ".mlr_cvars";
        std::vector<std::string> ours, lines;
        if (std::ifstream in{list}) {
            for (std::string l; std::getline(in, l);) if (!l.empty()) ours.push_back(l);
        }
        if (ours.empty() && wanted.empty()) continue;
        const bool there = ::stat(ini.c_str(), &st) == 0;
        if (there || errno != ENOENT) {
            // The file is written anew from these lines: one that cannot be read whole must not lose the player's settings.
            std::string text;
            if (std::ifstream in{ini, std::ios::binary}; there && in) text.assign(std::istreambuf_iterator<char>(in), {});
            if (!there || text.size() != static_cast<size_t>(st.st_size)) {
                MLR_LOGW(kTag, "UE cvars: %s cannot be read whole: left as it is, the settings asked for do not take part",
                         ini.c_str());
                continue;
            }
            std::istringstream all{text};
            for (std::string l; std::getline(all, l);) {
                if (!l.empty() && l.back() == '\r') l.pop_back();
                lines.push_back(l);
            }
        }
        if (!wanted.empty() && ::stat((ini + ".mlr_bak").c_str(), &st) != 0) {
            std::ofstream bak(ini + ".mlr_bak", std::ios::trunc);
            for (const auto& l : lines) bak << l << "\n";
        }
        // Take out last start's lines (exact text), then add this start's under [SystemSettings].
        size_t removed = 0;
        std::vector<std::string> out;
        for (const auto& l : lines) {
            bool mine = false;
            for (const auto& o : ours) mine = mine || l == o;
            if (mine) {
                ++removed;
            } else {
                out.push_back(l);
            }
        }
        if (!wanted.empty()) {
            size_t at = out.size();
            for (size_t i = 0; i < out.size(); ++i) {
                if (out[i] == "[SystemSettings]") {
                    at = i + 1;
                    break;
                }
            }
            if (at == out.size()) {
                if (!out.empty() && !out.back().empty()) out.push_back("");
                out.push_back("[SystemSettings]");
                at = out.size();
            }
            out.insert(out.begin() + static_cast<std::ptrdiff_t>(at), wanted.begin(), wanted.end());
        }
        {
            std::string text;
            for (const auto& l : out) text += l + "\n";
            write_text_whole(ini, text);
        }
        if (wanted.empty()) {
            ::unlink(list.c_str());
        } else {
            std::ofstream o(list, std::ios::trunc);
            for (const auto& w : wanted) o << w << "\n";
        }
        std::string all = wanted.empty() ? std::string("none set (no machlator_ue_cvars.txt, none in the game's settings)")
                                         : std::string("set under [SystemSettings]:");
        for (const auto& w : wanted) all += " " + w;
        MLR_LOGW(kTag, "UE cvars (%s, A/B test from %s; %zu from the game's settings): %zu line(s) of the last start taken out "
                 "of Engine.ini, %s", p.c_str(), src, from_settings, removed, all.c_str());
    }
}

// Unreal's Mac layer takes <bundle>/Contents/UE4/<project>/Binaries/Mac as the folder it started from, or the same under
// Engine, whichever is there; three folders up from it lie the game's data. Both are empty in a packed game, and a copy can
// lose empty folders (a zip, a file manager, a phone's cleaner). Then the engine takes the folder with the .app in it, finds
// no project and ends itself with _Exit(1) half a second after the start (Stray, issue 214). Made again here.
void restore_base_folder(const std::string& bundle) {
    namespace fs = std::filesystem;
    const auto below = [](const fs::path& dir, const char* name) -> fs::path {  // the folder `name` in any case; empty: none
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code kind;
            if (strcasecmp(it->path().filename().c_str(), name) == 0 && it->is_directory(kind)) return it->path();
        }
        return {};
    };
    if (bundle.empty()) return;
    const fs::path contents = below(bundle, "Contents");
    if (contents.empty()) return;
    for (const char* name : {"UE4", "UE"}) {
        const fs::path root = below(contents, name);
        if (root.empty()) continue;
        std::error_code ec;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            const fs::path binaries = below(it->path(), "Binaries");
            if (!binaries.empty() && !below(binaries, "Mac").empty()) return;  // as it was packed
        }
        fs::path at = root;
        for (const char* part : {"Engine", "Binaries", "Mac"}) {
            const fs::path there = below(at, part);
            at = there.empty() ? at / part : there;
        }
        ec.clear();
        fs::create_directories(at, ec);
        if (ec) {
            MLR_LOGW(kTag, "The game's copy has no Binaries/Mac folder and %s cannot be made (%s): the engine will not find its "
                     "data and end at once", at.c_str(), ec.message().c_str());
        } else {
            MLR_LOGW(kTag, "The game's copy had no Binaries/Mac folder (empty, but the engine finds its data from it): %s made",
                     at.c_str());
        }
        return;
    }
}

class UnrealModule final : public EngineModule {
public:
    const char* id() const override { return "unreal"; }
    const char* display_name() const override { return "Unreal Engine 4 / 5"; }

    // Lies of P and Stray (both 4.27) keep the engine and the project under <bundle>/Contents/UE4/.
    bool matches(const std::string& app_bundle_dir) const override {
        if (app_bundle_dir.empty()) return false;
        DIR* d = opendir(app_bundle_dir.c_str());
        if (!d) return false;
        std::string contents;
        while (dirent* e = readdir(d)) {
            if (strcasecmp(e->d_name, "Contents") == 0) {
                contents = app_bundle_dir + "/" + e->d_name;
                break;
            }
        }
        closedir(d);
        const bool ue = !contents.empty() && (has_dir_any_case(contents, "UE4") || has_dir_any_case(contents, "UE"));
        if (ue) g_bundle_dir = app_bundle_dir;
        return ue;
    }

    // <bundle>/Contents/UE or UE4/<project>/Content/*.metallib: the engine opens its native libraries by path, so a game
    // packed for that has them next to its .pak.
    std::vector<std::string> shader_libraries(const std::string& app_bundle_dir) const override {
        namespace fs = std::filesystem;
        auto below = [](const std::vector<fs::path>& dirs, auto&& wanted) {
            std::vector<fs::path> out;
            for (const fs::path& dir : dirs) {
                std::error_code ec;
                for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                    if (wanted(it->path())) out.push_back(it->path());
                }
            }
            return out;
        };
        auto named = [](const char* a, const char* b) {
            return [a, b](const fs::path& p) {
                return strcasecmp(p.filename().c_str(), a) == 0 || strcasecmp(p.filename().c_str(), b) == 0;
            };
        };
        const auto engines = below(below({app_bundle_dir}, named("Contents", "Contents")), named("UE", "UE4"));
        const auto projects = below(engines, [](const fs::path&) { return true; });
        const auto files = below(below(projects, named("Content", "Content")),
                                 [](const fs::path& p) { return strcasecmp(p.extension().c_str(), ".metallib") == 0; });
        std::vector<std::string> out;
        for (const fs::path& p : files) out.push_back(p.string());
        std::sort(out.begin(), out.end());
        return out;
    }

    void register_host_symbols(loader::SymbolResolver& resolver, loader::DyldRuntime& dyld) override {
        objc::register_block_classes();
        // UE4's Metal RHI presents from a thread whose outermost @autoreleasepool lives as long as the thread (Stray
        // 0.1.69: ~140 objects a second waited in it for ever). The frame pool is renewed at the runtime's own
        // presentDrawable:, so it needs no address in the game; it only ever drains what was autoreleased inside it.
        // One roll-back marker for both 0.1.74 changes: machlator_no_objc_lifecycle (applied before this point).
        if (objc::object_lifecycle()) {
            objc::set_frame_pools(true);
            MLR_LOGI(kTag, "Frame autorelease pools: on (renewed after each presentDrawable:, nested in the "
                     "game's pools)");
        } else {
            MLR_LOGI(kTag, "Frame autorelease pools: off (they come with the object life cycle, which is off)");
        }
        // The engine's Metal objects live in memory of its own allocator, and the -dealloc of one of them
        // (FMetalDeferredStats) counts the memory of freed textures down for the texture streamer.
        if (const char* v = std::getenv("MACHLATOR_ENGINE_OBJECTS"); v && std::strcmp(v, "0") == 0) {
            MLR_LOGW(kTag, "The engine's own Objective-C objects are not freed (MACHLATOR_ENGINE_OBJECTS=0): its texture "
                     "streamer counts freed textures as taken");
        } else {
            objc::add_game_memory_root("FApplePlatformObject");
        }
        // ADPF: Unreal builds a frame on GameThread, "RenderThread N" and RHIThread. The core's list has GameThread and
        // the committing thread (the RHI thread); without this the render thread got no hint.
        gfx::vk::perf_hint::add_frame_thread_prefix("RenderThread");
        gfx::vk::perf_hint::add_frame_thread_prefix("RHIThread");
        // Unreal Engine 5 takes its Metal memory in placement heaps of up to 1 GiB and fills them bit by bit: they get memory
        // where a buffer lies, not all of it at once (heapmem, "Placement heaps in pieces").
        ::setenv("MACHLATOR_HEAP_PIECES", "1", /*overwrite=*/0);
        frameworks::register_foundation_extras(resolver);
        frameworks::register_darwin_compat_shims(resolver, dyld);
        restore_base_folder(g_bundle_dir);
        check_user_resolution();
        log_preferences_settings();
        apply_user_cvars();
    }
};

UnrealModule g_module;
const EngineRegistration g_registration{&g_module};

// An Unreal game (Contents/UE or Contents/UE4) writes its log (LogOnline, LogEOS, LogNet: why a sign-in or a session
// failed) to Saved/Logs inside the app's private data. Unreal's -ABSLOG=<path> puts it next to the runtime's log, as
// <log>_ue.log (0.2.20: Palworld's EOS multiplayer), unless the game was given its own -ABSLOG.
void add_engine_log(LaunchArgs& la) {
    if (la.contents_dir.empty() || la.log_base.empty()) return;
    if (::access((la.contents_dir + "/UE").c_str(), F_OK) != 0 && ::access((la.contents_dir + "/UE4").c_str(), F_OK) != 0) {
        return;
    }
    for (const std::string& a : *la.args) {
        if (a.rfind("-ABSLOG=", 0) == 0 || a.rfind("-abslog=", 0) == 0) return;
    }
    const std::string ue_log = la.log_base + "_ue.log";
    MLR_LOGI(kTag, "Unreal Engine: asked to write its own log to %s (-ABSLOG); checked again in 60 s", ue_log.c_str());
    la.args->push_back("-ABSLOG=" + ue_log);
    // A Shipping build has file logging compiled out and never creates the file (Palworld, 0.2.21 log 074652: the line
    // above named a _ue.log that did not exist). Say so once the engine has had time to open it.
    std::thread([path = ue_log] {
        std::this_thread::sleep_for(std::chrono::seconds(60));
        if (::access(path.c_str(), F_OK) == 0) {
            MLR_LOGI(kTag, "Unreal Engine log: %s is being written", path.c_str());
        } else {
            MLR_LOGI(kTag, "Unreal Engine log: none after 60 s; this build writes no log of its own (a Shipping build "
                     "has file logging compiled out), so there is no _ue.log for it");
        }
    }).detach();
}

const LaunchArgsHookRegistration g_args_registration{&add_engine_log};

}  // namespace
}  // namespace machlator::engines::unreal
