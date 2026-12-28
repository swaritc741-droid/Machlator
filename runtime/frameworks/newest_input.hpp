#pragma once

#include <cmath>

namespace machlator::frameworks {

// What the player used last: the controller, or the pointer (mouse, finger). The pointer does not take over while something on the
// controller is held, nor for a shake: it has to travel some points, or click.
class NewestInput {
public:
    void pad(bool in_use) {
        pad_in_use_ = in_use;
        if (!in_use) return;
        pointer_ = false;
        travelled_ = 0.0;
    }

    void pointer_moved(double dx, double dy) {
        if (pad_in_use_ || pointer_) return;
        travelled_ += std::hypot(dx, dy);
        if (travelled_ >= kMeant) pointer_ = true;
    }

    void pointer_pressed() {
        if (!pad_in_use_) pointer_ = true;
    }

    bool pointer() const { return pointer_; }

private:
    static constexpr double kMeant = 8.0;
    bool pad_in_use_ = false;
    bool pointer_ = false;
    double travelled_ = 0.0;
};

}  // namespace machlator::frameworks
