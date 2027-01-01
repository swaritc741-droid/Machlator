// Unity games (UnityPlayer.dylib): what the runtime changes in the engine itself. Found by the names of Unity's script
// interface, so it holds for any game of the engine; no game is named here.
//
// Draw order (0.3.75). The player sorts opaque objects from near to far, so that what lies behind is rejected by the
// depth test before its pixels are shaded - except on a GPU with "hidden surface removal", where it sorts only to save
// state changes. It takes every GPU of an Apple family for such a one, and ours answers supportsFamily: Apple1..7 = YES
// (shader variants, formats and memory types hang on that answer, so it stays). Phone GPUs have no such hardware: each
// hidden pixel drawn in the wrong order is shaded for nothing. The player keeps the property as one byte of its
// graphics capabilities; it is read every frame by the built-in render loops and, through
// SystemInfo.hasHiddenSurfaceRemovalOnGPU, by the scripted pipelines. Here it is cleared once the player has filled it.
// The picture does not change: this is how Unity draws on a Mac with an AMD or Intel GPU.

#include <unistd.h>

#include <atomic>
#include <cstring>
#include <string>
#include <vector>

#include "../../core/logger.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../game/engine_module.hpp"
#include "../../game/game_runner.hpp"
#include "../../graphics/metal/metal_api.hpp"
#include "../../loader/dyld_compat.hpp"
#include "unity_script_calls.hpp"

namespace machlator::engines::unity {
namespace {

constexpr const char* kTag = "MLR_UNITY";

using CapsFn = uint8_t* (*)();
CapsFn g_caps = nullptr;       // written before the present observer is added
uint32_t g_hsr_offset = 0;
std::atomic<bool> g_draw_order_done{false};

// After each present: the player fills its capabilities when it makes the graphics device (before the first frame) and
// may do so again with a new device.
void keep_depth_sorting(uint64_t frame) {
    if (g_draw_order_done.load(std::memory_order_relaxed)) return;
    uint8_t* caps = g_caps();
    if (!caps) return;
    uint8_t* flag = caps + g_hsr_offset;
    const uint8_t v = __atomic_load_n(flag, __ATOMIC_RELAXED);
    if (v == 0) return;
    static std::atomic<uint32_t> s_logs{0};
    if (v != 1) {
        MLR_LOGW(kTag, "Draw order: the capability byte holds %u, not a yes / no: left alone", v);
        g_draw_order_done.store(true, std::memory_order_relaxed);
        return;
    }
    __atomic_store_n(flag, uint8_t{0}, __ATOMIC_RELAXED);
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
        MLR_LOGI(kTag, "Draw order: opaque objects are sorted near to far from frame %llu on (the player took the GPU for "
                 "one with Apple's hidden surface removal)", static_cast<unsigned long long>(frame));
    }
}

void on_player_mapped(loader::LoadedImage& img, const game::RunnerConfig& cfg) {
    const std::string& path = img.parsed.path;
    const size_t slash = path.rfind('/');
    if (path.compare(slash == std::string::npos ? 0 : slash + 1, std::string::npos, "UnityPlayer.dylib") != 0) return;
    if (g_caps) return;
    if (cfg.ab_flags & game::RunnerConfig::kExpAppleDrawOrder) {
        MLR_LOGW(kTag, "Debug (launcher): Unity's draw order stays as on an Apple GPU (not sorted near to far)");
        return;
    }
    PlayerImage p;
    auto range = [&img](const loader::ParsedSection& s) {
        const auto* host = static_cast<const uint8_t*>(img.vm_to_host(s.addr));
        return PlayerImage::Range{reinterpret_cast<uint64_t>(host), host, host ? s.size : 0};
    };
    constexpr uint32_t kSectionType = 0xFF, kZeroFill = 1, kThreadZeroFill = 0x12;
    for (const loader::ParsedSegment& seg : img.parsed.segments) {
        for (const loader::ParsedSection& s : seg.sections) {
            const uint32_t type = s.flags & kSectionType;
            if (type == kZeroFill || type == kThreadZeroFill) continue;
            if (seg.segname == "__TEXT" && s.sectname == "__text") p.text = range(s);
            if (seg.segname == "__TEXT" && s.sectname == "__cstring") p.strings = range(s);
            if (seg.segname.rfind("__DATA", 0) == 0 || seg.segname.rfind("__AUTH", 0) == 0) p.data.push_back(range(s));
        }
    }
    if (!p.text.bytes || !p.strings.bytes) return;
    CapFlag hsr, reversed_z;
    const uint64_t call = find_script_call(p, "UnityEngine.SystemInfo::HasHiddenSurfaceRemovalOnGPU");
    const uint64_t other = find_script_call(p, "UnityEngine.SystemInfo::UsesReversedZBuffer");
    // A second capability must come out of the same structure, or the tables were not read right.
    if (!call || !other || !read_cap_flag(p, call, hsr) || !read_cap_flag(p, other, reversed_z) ||
        hsr.caps_fn != reversed_z.caps_fn || hsr.offset == reversed_z.offset) {
        MLR_LOGW(kTag, "Draw order: this Unity version keeps the capability elsewhere (call %s, function %s): not changed",
                 call ? "found" : "not found", hsr.caps_fn ? "read" : "not read");
        return;
    }
    g_caps = reinterpret_cast<CapsFn>(hsr.caps_fn);
    g_hsr_offset = hsr.offset;
    gfx::metal::add_present_observer(&keep_depth_sorting);
    MLR_LOGI(kTag, "Draw order: hasHiddenSurfaceRemovalOnGPU is byte 0x%x of the player's graphics capabilities", hsr.offset);
}

game::ImageHookRegistration g_registration(&on_player_mapped);

// The player writes its own log, the one that says why a scene did not load or a shader was rejected, to
// ~/Library/Logs/<company>/<product>/Player.log: inside the app's private data, out of the player's reach (black
// screens of 0.2.17). Unity's documented -logFile <path> puts it next to the runtime's log instead, as <log>_unity.log,
// unless the game was given its own -logFile; its lines are copied into the runtime's log too (game::copy_game_log).
bool exists(const std::string& path) { return ::access(path.c_str(), F_OK) == 0; }

// A Unity game: the player as a library of its own (2019.3 on), or its data folder (every version; older players are
// inside the executable).
bool is_unity_bundle(const std::string& contents) {
    return exists(contents + "/Frameworks/UnityPlayer.dylib") || exists(contents + "/Resources/Data/globalgamemanagers") ||
           exists(contents + "/Resources/Data/mainData");
}

void add_player_log(game::LaunchArgs& la) {
    if (la.contents_dir.empty() || !is_unity_bundle(la.contents_dir)) return;
    // What the frameworks are told of the player, before its first frame:
    //  - its frame timer, -[PlayerAppDelegate TimerTick] (-UpdatePlayer in the versions before 6000), which the frame limit
    //    and the panel's pace hold;
    //  - its window size and mode in PlayerPrefs ("Screenmanager ..."), which come from the launcher at every start: a size
    //    kept from the last run would win over the one the player chose now.
    frameworks::add_frame_timer_selector("TimerTick");
    frameworks::add_frame_timer_selector("UpdatePlayer");
    frameworks::add_unkept_defaults_prefix("Screenmanager ");
    //  - that its window for the resolution (Unity up to 2019.2, a game's own choice) is shown only while Alt is held: the
    //    window comes out of a nib, which the frameworks do not load, and the player ended itself over it (TerraTech).
    frameworks::set_run_default("Screenmanager Press alt to display", "YES");
    if (la.log_base.empty() || !exists(la.contents_dir + "/Frameworks/UnityPlayer.dylib")) return;
    for (const std::string& a : *la.args) {
        if (a == "-logFile" || a == "-logfile") return;
    }
    std::string log = la.log_base + "_unity.log";
    MLR_LOGI(kTag, "Unity player: its own log goes to %s (-logFile)", log.c_str());
    game::copy_game_log(log, "MLR_UNITY");
    la.args->push_back("-logFile");
    la.args->push_back(std::move(log));
}

game::LaunchArgsHookRegistration g_args_registration(&add_player_log);

}  // namespace
}  // namespace machlator::engines::unity
