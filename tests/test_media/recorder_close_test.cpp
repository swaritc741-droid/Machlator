// fsync/close are the last writes of a recording. If either fails, close() has to report the recording as failed
// with the operating system's reason, but keep the partial MP4: unlinking it would remove what may still be playable.
// The decision tested here is the production one in runtime/media/recorder_close.hpp, without Android's media APIs.

#include "../../runtime/media/recorder_close.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

using machlator::media::recorder::CloseDecision;
using machlator::media::recorder::recorder_close_decision;

bool has_reason(const CloseDecision& d, int error) {
    return d.error.find(std::strerror(error)) != std::string::npos;
}

}  // namespace

int main() {
    {
        const CloseDecision d = recorder_close_decision(true, 25, true, "", 0, 0);
        check(d.ok && d.error.empty() && !d.remove_file, "a cleanly written recording stays successful");
    }
    {
        const CloseDecision d = recorder_close_decision(true, 25, true, "", ENOSPC, 0);
        check(!d.ok, "an fsync failure fails the recording");
        check(has_reason(d, ENOSPC), "an fsync failure reports the operating system's reason");
        check(!d.remove_file, "an fsync failure keeps the partial file");
    }
    {
        const CloseDecision d = recorder_close_decision(true, 25, true, "", 0, EIO);
        check(!d.ok, "a close failure fails the recording");
        check(has_reason(d, EIO), "a close failure reports the operating system's reason");
        check(!d.remove_file, "a close failure keeps the partial file");
    }
    {
        const CloseDecision d = recorder_close_decision(true, 0, true, "", 0, 0);
        check(!d.ok && d.remove_file && d.error == "the game showed no frame",
              "a recording with no frame is still removed as unusable");
    }
    {
        const CloseDecision d = recorder_close_decision(true, 25, false, "", 0, 0);
        check(!d.ok && d.remove_file && d.error == "the file could not be finished",
              "a file whose muxer cannot finish is still removed as unusable");
    }
    {
        const CloseDecision d = recorder_close_decision(true, 0, true, "", ENOSPC, 0);
        check(!d.ok && d.remove_file && has_reason(d, ENOSPC),
              "an unusable empty file is still removed when flushing also fails");
    }
    {
        const CloseDecision d = recorder_close_decision(true, 25, false, "the encoder stopped", EIO, 0);
        check(!d.ok && d.remove_file && d.error.find("the encoder stopped") != std::string::npos && has_reason(d, EIO),
              "combined failures keep their reasons and the muxer failure still removes the file");
    }

    std::printf("recorder close: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
