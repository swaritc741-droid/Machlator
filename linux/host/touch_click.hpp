#pragma once

#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <utility>

namespace machlator::linux_host {

// A finger as the mouse, as in the APK (ControlsEngine.kt): the pointer goes there at once, the button down follows a moment later,
// or as soon as the finger moves away. A menu that takes a click only on the entry the pointer is over sees it there first. A quick
// tap waits the same time and is held for a moment: a game that asks for the button once a frame sees it down.
class TouchClick {
public:
    using Time = std::chrono::steady_clock::time_point;
    static constexpr std::chrono::milliseconds kHover{80};
    static constexpr std::chrono::milliseconds kPress{40};
    static constexpr float kSlip = 0.02f;

    TouchClick(std::function<void(float, float)> move, std::function<void(bool)> button)
        : move_(std::move(move)), button_(std::move(button)) {}

    bool waiting() const { return state_ == State::hover || state_ == State::release; }
    Time due() const { return due_; }

    void down(uint32_t id, float x, float y, Time now) {
        if (state_ != State::idle && !lifted_) return;
        finish();
        id_ = id;
        x_ = x;
        y_ = y;
        lifted_ = false;
        state_ = State::hover;
        due_ = now + kHover;
        move_(x, y);
    }

    void move(uint32_t id, float x, float y) {
        if (state_ == State::idle || lifted_ || id != id_) return;
        if (state_ == State::hover) {
            if (std::hypot(x - x_, y - y_) <= kSlip) return;
            press();
        }
        move_(x, y);
    }

    void up(uint32_t id, float x, float y) {
        if (state_ == State::idle || lifted_ || id != id_) return;
        move(id, x, y);
        lifted_ = true;
        if (state_ == State::held) release();
    }

    void tick(Time now) {
        if (!waiting() || now < due_) return;
        if (state_ == State::release) {
            release();
            return;
        }
        press();
        if (!lifted_) return;
        state_ = State::release;
        due_ = now + kPress;
    }

private:
    enum class State { idle, hover, held, release };

    void press() {
        state_ = State::held;
        button_(true);
    }
    void release() {
        state_ = State::idle;
        button_(false);
    }
    void finish() {
        if (state_ == State::hover) press();
        if (state_ != State::idle) release();
    }

    std::function<void(float, float)> move_;
    std::function<void(bool)> button_;
    State state_ = State::idle;
    uint32_t id_ = 0;
    float x_ = 0.0f, y_ = 0.0f;
    bool lifted_ = false;
    Time due_{};
};

}  // namespace machlator::linux_host
