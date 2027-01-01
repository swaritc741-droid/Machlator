#pragma once

// The end-of-recording file decision, without Android's media APIs around it (tests/test_media): whether the file is
// usable, whether it is removed, and the reason handed to the player.

#include <cstdint>
#include <cstring>
#include <string>

namespace machlator::media::recorder {

struct CloseDecision {
    bool ok;
    bool remove_file;
    std::string error;
};

inline CloseDecision recorder_close_decision(bool muxing, uint64_t video_packets, bool muxer_stopped,
                                             const std::string& recording_error, int fsync_errno, int close_errno) {
    CloseDecision out{muxing && video_packets > 0, false, recording_error};
    if (muxing && !muxer_stopped) {
        out.ok = false;
        if (out.error.empty()) out.error = "the file could not be finished";
    }
    // Removal is for a file that cannot be used at all. A flush failure does not add to it: as far as a partial
    // file's bytes reached storage, a player can still watch it.
    out.remove_file = !out.ok;
    if (!out.ok && out.error.empty()) out.error = "the game showed no frame";
    std::string flush_error;
    auto add_error = [&](const char* call, int error) {
        if (!error) return;
        if (!flush_error.empty()) flush_error += "; ";
        flush_error += call;
        flush_error += ": ";
        flush_error += std::strerror(error);
    };
    add_error("fsync", fsync_errno);
    add_error("close", close_errno);
    if (!flush_error.empty()) {
        out.ok = false;
        if (!out.error.empty()) out.error += "; ";
        out.error += "the file could not be written to storage: " + flush_error;
    }
    return out;
}

}  // namespace machlator::media::recorder
