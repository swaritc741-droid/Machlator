#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "core/host_window.hpp"

namespace machlator::game {
class GameProfile;
}

namespace machlator::linux_host {

// The game's X11 window (through xcb) and its keyboard / mouse input. Under gamescope it is shown full screen as the
// focused Steam game: it carries STEAM_GAME = $SteamAppId, the property Steam's overlay sets on a native game's window.
class HostWindow {
public:
    // width / height 0: the screen's size.
    bool open(const std::string& title, uint32_t width, uint32_t height);
    ANativeWindow* native() { return &native_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    float refresh_hz() const { return refresh_hz_; }
    // The frame rate limit in effect at open: MLR_FPS_LIMIT, or gamescope's GAMESCOPE_FPS_LIMIT root property (Steam's
    // QAM frame limit slider); 0 = none. Linux counterpart of the Android launcher's nativeSetFpsLimit.
    uint32_t fps_limit() const { return fps_limit_.load(std::memory_order_relaxed); }
    // True when MLR_FPS_LIMIT set the limit: changes of GAMESCOPE_FPS_LIMIT are then ignored.
    bool fps_limit_locked() const { return fps_limit_locked_; }
    // Called whenever GAMESCOPE_FPS_LIMIT changes while the game runs (from the input or the fps watcher thread).
    void set_fps_limit_callback(void (*cb)(uint32_t)) { fps_limit_cb_ = cb; }
    // Reads X11 events on a thread of its own and hands them to the runtime (frameworks::push_*).
    void start_input_thread();

private:
    void input_loop();
    void fps_watch_loop();
    void update_fps_limit(uint32_t limit);
    ANativeWindow native_{};
    uint32_t width_ = 0, height_ = 0;
    float refresh_hz_ = 60.0f;
    uint32_t delete_atom_ = 0;
    int xi_opcode_ = -1;  // XInput's major opcode once touch events are selected, else -1
    // Frame rate limit (gamescope GAMESCOPE_FPS_LIMIT / MLR_FPS_LIMIT).
    std::atomic<uint32_t> fps_limit_{0};
    bool fps_limit_locked_ = false;  // MLR_FPS_LIMIT: the root property is not watched
    bool fps_watch_on_input_conn_ = false;  // watched on native_.xcb_connection in input_loop()
    void* fps_conn_ = nullptr;              // xcb_connection_t* of the watch display when it is another one (:0)
    uint32_t fps_root_ = 0;                 // xcb_window_t whose property is watched
    uint32_t fps_limit_atom_ = 0;           // xcb_atom_t GAMESCOPE_FPS_LIMIT
    uint32_t fps_feedback_atom_ = 0;        // xcb_atom_t GAMESCOPE_LIMITER_FEEDBACK
    void (*fps_limit_cb_)(uint32_t) = nullptr;
};

// Controllers through SDL2's game controller API (opened at run time; without it there is no controller input).
// `profile`: of a game whose own controller support the player asked for; it is on while a controller is connected. Else null.
void start_gamepad_thread(game::GameProfile* profile);

}  // namespace machlator::linux_host
