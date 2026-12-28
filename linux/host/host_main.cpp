// Machlator on Linux: runs a macOS arm64 game bundle as a Steam game would run, in an X11 window.
//
//   machlator [--data DIR] [--log FILE] [--width W --height H] <Game.app | folder with a .app | executable> [args...]
//   machlator --cloud-sync-exit --data DIR [NAME=VALUE...]   (the Steam Cloud sync after a game, host_cloud.hpp)
//
// Started by the Steam compatibility tool (linux/steam/machlator-tool) for games whose macOS depot Steam downloaded,
// or by hand. It is the Linux counterpart of android-app/src/main/cpp/jni_bridge.cpp: it finds the bundle, makes the
// window, turns X11 and controller input into the runtime's input calls and runs the game on the main thread.
#include <dlfcn.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unwind.h>
#include <xcb/xcb.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "core/host_window.hpp"
#include "frameworks/frameworks_core.hpp"
#include "game/game_profile.hpp"
#include "game/game_runner.hpp"
#include "graphics/metal/metal_api.hpp"
#include "host_cloud.hpp"
#include "host_input.hpp"
#include "host_net.hpp"
#include "host_plist.hpp"

namespace fs = std::filesystem;

namespace machlator::linux_host {
bool tls_slot_app_ok();
}

extern "C" void darwin_set_reported_memory(uint64_t bytes);  // runtime/darwin/darwin_sysctl_env.cpp

namespace {

using namespace machlator::linux_host;

struct Options {
    std::string target;
    std::string data_dir;
    std::string log_file;
    uint32_t width = 0;
    uint32_t height = 0;
    bool debug_log = false;
    std::vector<std::string> game_args;
};

void usage() {
    std::fprintf(stderr,
                 "usage: machlator [--data DIR] [--log FILE] [--width W --height H] [--debug] "
                 "<Game.app | folder | executable> [game args...]\n");
}

bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](std::string& out) {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        std::string v;
        if (!o.target.empty()) {
            o.game_args.push_back(a);
        } else if (a == "--data") {
            if (!next(o.data_dir)) return false;
        } else if (a == "--log") {
            if (!next(o.log_file)) return false;
        } else if (a == "--width") {
            if (!next(v)) return false;
            o.width = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
        } else if (a == "--height") {
            if (!next(v)) return false;
            o.height = static_cast<uint32_t>(std::strtoul(v.c_str(), nullptr, 10));
        } else if (a == "--debug") {
            o.debug_log = true;
        } else if (a == "--help" || a == "-h") {
            return false;
        } else {
            o.target = a;
        }
    }
    return !o.target.empty();
}

// The app bundle the target names: the bundle itself, a file inside it, the only .app in a folder, or a folder that is
// a bundle without the .app name (Contents/Info.plist).
std::string find_bundle(const std::string& target) {
    std::error_code ec;
    fs::path p = fs::absolute(target, ec).lexically_normal();
    if (!p.has_filename()) p = p.parent_path();  // "dir/" -> "dir"
    for (fs::path q = p; !q.empty() && q != q.root_path(); q = q.parent_path()) {
        if (q.extension() == ".app" && fs::is_directory(q, ec)) return q.string();
    }
    if (fs::is_directory(p, ec)) {
        std::string found;
        for (const auto& e : fs::directory_iterator(p, ec)) {
            if (e.path().extension() == ".app" && e.is_directory(ec)) {
                if (!found.empty()) return {};  // more than one: the target must name it
                found = e.path().string();
            }
        }
        if (!found.empty()) return found;
    }
    // Without a .app: a folder with Contents/Info.plist. Steam installs some games' bundle as the game folder itself
    // (Dome Keeper).
    for (fs::path q = p; !q.empty() && q != q.root_path(); q = q.parent_path()) {
        if (fs::is_regular_file(q / "Contents" / "Info.plist", ec)) return q.string();
    }
    return {};
}

std::string env_or(const char* name, const std::string& fallback) {
    const char* v = std::getenv(name);
    return v && *v ? std::string(v) : fallback;
}

std::string default_data_root() {
    const std::string home = env_or("HOME", "/tmp");
    return env_or("XDG_DATA_HOME", home + "/.local/share") + "/machlator";
}

std::string safe_name(std::string s) {
    for (char& c : s) {
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_')) c = '_';
    }
    return s.empty() ? std::string("game") : s;
}

std::string gamescope_edid_path() {
    int screen_num = 0;
    xcb_connection_t* c = xcb_connect(nullptr, &screen_num);
    std::string path;
    if (!xcb_connection_has_error(c)) {
        static constexpr char name[] = "GAMESCOPE_DISPLAY_EDID_PATH";
        xcb_intern_atom_reply_t* atom = xcb_intern_atom_reply(c, xcb_intern_atom(c, 1, sizeof(name) - 1, name), nullptr);
        xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
        for (int i = 0; i < screen_num && it.rem; ++i) xcb_screen_next(&it);
        if (atom && atom->atom != XCB_ATOM_NONE && it.rem) {
            xcb_get_property_reply_t* prop = xcb_get_property_reply(
                c, xcb_get_property(c, 0, it.data->root, atom->atom, XCB_GET_PROPERTY_TYPE_ANY, 0, 1024), nullptr);
            if (prop && prop->format == 8)
                path.assign(static_cast<const char*>(xcb_get_property_value(prop)), xcb_get_property_value_length(prop));
            std::free(prop);
        }
        std::free(atom);
    }
    xcb_disconnect(c);
    return path;
}

bool read_display_hdr() {
    const std::string path = gamescope_edid_path();
    FILE* f = path.empty() ? nullptr : std::fopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t edid[512];
    const size_t size = std::fread(edid, 1, sizeof(edid), f);
    std::fclose(f);
    for (size_t b = 128; b + 128 <= size; b += 128) {
        const uint8_t* e = edid + b;
        if (e[0] != 0x02) continue;  // not a CTA-861 extension
        for (size_t i = 4; i < e[2] && i < 128;) {
            const size_t len = e[i] & 31;
            if (i + len >= 128) break;
            if ((e[i] >> 5) == 7 && len >= 3 && e[i + 1] == 6) {  // extended tag 6: HDR static metadata
                if (!(e[i + 2] & 4)) return false;                 // EOTF bit 2: SMPTE ST 2084
                auto nits = [](uint8_t code) { return code ? 50.0f * std::exp2(code / 32.0f) : 0.0f; };  // 0: no data
                const float max = len >= 4 ? nits(e[i + 4]) : 0.0f;
                const float avg = len >= 5 ? nits(e[i + 5]) : max;
                const float min = len >= 6 ? max * (e[i + 6] / 255.0f) * (e[i + 6] / 255.0f) / 100.0f : 0.0f;
                machlator::frameworks::set_display_hdr(2u, max, avg, min);  // bit 1: HDR10
                return true;
            }
            i += len + 1;
        }
    }
    return false;
}

std::atomic<int> g_quit_signals{0};

void on_quit_signal(int) {
    // Steam's Stop (SIGINT, then SIGTERM a second later and SIGKILL about a second after that) and Ctrl+C: the game is
    // asked to quit like Cmd+Q would. A second signal, or a game that has not quit 10 s after the first, ends the
    // process.
    if (g_quit_signals.fetch_add(1) == 0) {
        machlator::linux_host::cloud_quit_requested();
        machlator::frameworks::request_app_quit();
        std::thread([] {
            std::this_thread::sleep_for(std::chrono::seconds(10));
            machlator::linux_host::cloud_push();
            _exit(0);
        }).detach();
    } else {
        _exit(0);
    }
}

// An uncaught C++ exception ends the process: the stack of the throw goes to the log first, as module + offset
// (llvm-symbolizer on the unstripped linux/out/machlator names the runtime's frames).
[[noreturn]] void on_terminate() {
    std::fprintf(stderr, "machlator: uncaught C++ exception");
    if (std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception& x) {
            std::fprintf(stderr, ": %s", x.what());
        } catch (...) {
        }
    }
    std::fprintf(stderr, "; stack of the throw:\n");
    int depth = 0;
    _Unwind_Backtrace(
        [](_Unwind_Context* ctx, void* arg) -> _Unwind_Reason_Code {
            int& n = *static_cast<int*>(arg);
            const uintptr_t pc = _Unwind_GetIP(ctx);
            if (pc == 0 || n >= 48) return _URC_END_OF_STACK;
            Dl_info info{};
            if (dladdr(reinterpret_cast<void*>(pc), &info) && info.dli_fname) {
                std::fprintf(stderr, "  #%02d %s+0x%lx %s\n", n, info.dli_fname,
                             static_cast<unsigned long>(pc - reinterpret_cast<uintptr_t>(info.dli_fbase)),
                             info.dli_sname ? info.dli_sname : "");
            } else {
                std::fprintf(stderr, "  #%02d 0x%lx\n", n, static_cast<unsigned long>(pc));
            }
            ++n;
            return _URC_NO_REASON;
        },
        &depth);
    std::fflush(stderr);
    std::abort();
}

}  // namespace

int main(int argc, char** argv) {
    std::set_terminate(&on_terminate);
    if (argc > 1 && std::strcmp(argv[1], "--cloud-sync-exit") == 0) {
        return machlator::linux_host::cloud_sync_exit(argc, argv);
    }
    Options opt;
    if (!parse_args(argc, argv, opt)) {
        usage();
        return 2;
    }
    if (!tls_slot_app_ok()) return 1;

    const std::string bundle = find_bundle(opt.target);
    if (bundle.empty()) {
        std::fprintf(stderr, "machlator: no app bundle found at %s\n", opt.target.c_str());
        return 1;
    }
    const BundleInfo info = read_bundle_info(bundle);
    if (info.executable.empty()) {
        std::fprintf(stderr, "machlator: %s/Contents/Info.plist names no CFBundleExecutable\n", bundle.c_str());
        return 1;
    }
    const std::string exe = bundle + "/Contents/MacOS/" + info.executable;
    if (access(exe.c_str(), R_OK) != 0) {
        std::fprintf(stderr, "machlator: executable %s is missing\n", exe.c_str());
        return 1;
    }

    const std::string id = info.identifier.empty() ? fs::path(bundle).stem().string() : info.identifier;
    std::string data_dir = opt.data_dir.empty() ? default_data_root() + "/" + safe_name(id) : opt.data_dir;
    std::error_code ec;
    fs::create_directories(data_dir + "/logs", ec);
    std::string log_file = opt.log_file;
    if (log_file.empty()) {
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", std::localtime(&now));
        log_file = data_dir + "/logs/machlator_" + stamp + ".log";
    }

    HostWindow window;
    if (!window.open(info.name.empty() ? id : info.name, opt.width, opt.height)) return 1;

    machlator::game::RunnerConfig cfg;
    cfg.app_bundle_dir = bundle;
    cfg.exe_path = exe;
    cfg.bundle_id = id;
    cfg.game_root = fs::path(bundle).parent_path().string();
    cfg.data_dir = data_dir;
    cfg.log_file_path = log_file;
    cfg.window = window.native();
    cfg.width = window.width();
    cfg.height = window.height();
    cfg.min_log_level = opt.debug_log ? machlator::LogLevel::Debug : machlator::LogLevel::Info;
    cfg.display_hz = window.refresh_hz();
    // Android's launcher calls nativeSetGameScreenRate() with the display's refresh rate; the Linux host has no
    // launcher, so hand the rate reported by HostWindow::refresh_hz() to the frameworks. Otherwise DisplayConfig's
    // refresh_hz stays at its 60 Hz default and the game (CVDisplayLink / NSScreen / CGDisplayMode) runs at 60 Hz.
    machlator::frameworks::set_screen_rate(cfg.display_hz);
    machlator::game::GameProfile* profile = machlator::game::find_profile(id);
    if (profile) cfg.profile_id = profile->id();
    // Steam's HDR switch still decides: with it off, gamescope offers no HDR10 surface.
    cfg.hdr_output = read_display_hdr();
    if (!opt.game_args.empty()) machlator::game::set_store_args(opt.game_args);
    // The APK's "Memory for the game": what the game is told it has, so it sizes its caches (and Cyberpunk 2077's
    // profile its texture and ray tracing budgets) for that. Unset: the device's RAM.
    if (const char* mb = std::getenv("MACHLATOR_GAME_MEMORY_MB")) {
        const unsigned long long v = std::strtoull(mb, nullptr, 10);
        if (v > 0) darwin_set_reported_memory(static_cast<uint64_t>(v) << 20);
    }
    // The launcher's Debug tab is the Android app's; on Linux the same diagnostics are reachable from the environment:
    // GPU profiling, driver shader statistics, and the present brightness probe, which copies an 8x8 grid of the
    // swapchain image back and logs its luma (min/avg/max, black frames, "presented without being rendered") every
    // 10 s. Added for a macOS game whose picture stays black while presents and draws are reported (No Man's Sky,
    // mac-experiment/recon/03-boot-log.md): the probe tells a black *content* from a broken *display* path.
    if (const char* pd = std::getenv("MACHLATOR_PERF_DIAG")) cfg.perf_diagnostics = (pd[0] != '\0' && pd[0] != '0');

    std::fprintf(stderr, "machlator: %s (%s) %ux%u, data %s, log %s\n", bundle.c_str(), id.c_str(), cfg.width,
                 cfg.height, data_dir.c_str(), log_file.c_str());

    // Select the MetalFX temporal upscaler backend (Linux counterpart of the Android launcher's setting):
    //   sgsr2 / 1 = Snapdragon Game Super Resolution 2 (2-pass compute; 4x faster than FSR 3.1 on Adreno)
    //   fsr3  / 2 = AMD FSR 3.1 (8-pass compute, current default)
    //   fsr4  / 3 = FSR 3.1 + INT8 network
    if (const char* up = std::getenv("MACHLATOR_MTLFX_UPSCALER"); up && *up) {
        if (std::strcmp(up, "sgsr2") == 0 || std::strcmp(up, "1") == 0) {
            machlator::gfx::metal::set_mtlfx_upscaler(1u);
        } else if (std::strcmp(up, "fsr3") == 0 || std::strcmp(up, "2") == 0) {
            machlator::gfx::metal::set_mtlfx_upscaler(2u);
        } else if (std::strcmp(up, "fsr4") == 0 || std::strcmp(up, "3") == 0) {
            machlator::gfx::metal::set_mtlfx_upscaler(3u);
        } else {
            std::fprintf(stderr, "machlator: unknown MACHLATOR_MTLFX_UPSCALER='%s' (expected sgsr2|fsr3|fsr4)\n", up);
        }
    }

    struct sigaction sa{};
    sa.sa_handler = on_quit_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    // Frame rate limit: MLR_FPS_LIMIT or gamescope's GAMESCOPE_FPS_LIMIT root property (Steam's QAM frame limit
    // slider), also followed while the game runs. The game's frame timer is held to it (gfx::metal::set_fps_limit):
    // the Linux counterpart of the Android launcher's nativeSetFpsLimit.
    machlator::gfx::metal::set_fps_limit(window.fps_limit());
    window.set_fps_limit_callback(&machlator::gfx::metal::set_fps_limit);
    if (window.fps_limit() != 0) {
        std::fprintf(stderr, "machlator: FPS limit %u (%s)\n", window.fps_limit(),
                     window.fps_limit_locked() ? "MLR_FPS_LIMIT" : "GAMESCOPE_FPS_LIMIT");
    } else {
        std::fprintf(stderr, "machlator: FPS limit off\n");
    }

    window.start_input_thread();
    // The panel's switch "The game's own gamepad controls" (Android): Path of Exile's program holds them, its Mac build does not
    // offer them. As there they are off until the player asks: the game is online, and its program in memory is changed for it.
    const char* own_pad = std::getenv("MACHLATOR_OWN_GAMEPAD");
    start_gamepad_thread(own_pad && own_pad[0] == '1' ? profile : nullptr);
    machlator::linux_host::init_host_net();
    machlator::linux_host::cloud_pull(data_dir);
    machlator::game::set_game_end_hook(&machlator::linux_host::cloud_push);
    const int rc = machlator::game::run_game(cfg);
    std::fprintf(stderr, "machlator: game returned %d\n", rc);
    machlator::linux_host::cloud_push();
    // The runtime's threads (and the game's) are not unwound: leave without running static destructors under them.
    std::fflush(nullptr);
    _exit(rc);
}
