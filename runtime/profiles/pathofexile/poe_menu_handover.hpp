#pragma once

#include <cstdint>

namespace machlator::profiles::pathofexile {

// Path of Exile 2, from the controller back to the pointer. The game does that by itself on a click no menu wants, or when its
// controller is gone; with a menu open every click belongs to the menu, and a finger could pick nothing after one press on the
// controller. So the controller is "gone" while the pointer is the input used last (ask), with two exceptions:
//   * the escape menu keeps the controller's layout when the controller goes while it is open: the game gets a press of the menu
//     button first (presses_start), and the pointer takes over once the menu is closed;
//   * a click that comes while the game still follows the controller opens its chat, and with the chat open it does not change over:
//     the click waits in the queue (click_waits) until the game has stopped asking for the controller.
// A menu that does not close and a game that does not let go are given up after a moment.
class MenuHandover {
public:
    enum class Step { kStay, kLeave };

    Step ask(bool pointer_is_newest, bool menu_open, int64_t now_ms) {
        asked_ms_ = now_ms;
        if (!pointer_is_newest) {
            closing_ = waited_out_ = false;
            return Step::kStay;
        }
        if (menu_open) {
            if (!closing_) began_ms_ = now_ms;
            closing_ = true;
            open_ms_ = now_ms;
            return Step::kStay;
        }
        if (closing_ && now_ms - open_ms_ < kSettleMs) return Step::kStay;
        closing_ = false;
        return Step::kLeave;
    }

    bool presses_start(int64_t now_ms) const {
        const int64_t since = now_ms - began_ms_;
        return closing_ && now_ms - open_ms_ < kPressMs && since < kGiveUpMs && since % kPeriodMs < kPressMs;
    }

    bool click_waits(int64_t waited_ms, int64_t now_ms) {
        if (waited_ms >= kLongestWaitMs) waited_out_ = true;
        return !waited_out_ && now_ms - asked_ms_ < kStillAskingMs;
    }

private:
    static constexpr int64_t kPressMs = 120;        // the menu button is down for so long,
    static constexpr int64_t kPeriodMs = 400;       // again after this while the menu is there,
    static constexpr int64_t kGiveUpMs = 1200;      // and no more after this
    static constexpr int64_t kSettleMs = 250;       // between the menu's end and the controller's
    static constexpr int64_t kStillAskingMs = 100;  // the game asks each frame while it follows the controller
    static constexpr int64_t kLongestWaitMs = 1600;
    bool closing_ = false;
    bool waited_out_ = false;
    int64_t began_ms_ = 0;
    int64_t open_ms_ = 0;
    int64_t asked_ms_ = -kStillAskingMs;
};

}  // namespace machlator::profiles::pathofexile
