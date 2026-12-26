// What the phone says of itself between two "Device state" lines (every 10 s): the watts the launcher works out of the
// battery (HudPower.kt, every 2 s) and the GPU's clock out of the kernel driver's own books. Pure arithmetic and text, no
// files and no Vulkan here (tests/test_metal_logic/device_readings_test.cpp).
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

namespace machlator::gfx::metal::readings {

// As PowerKind in HudPower.kt, in its order.
enum class Power : int { Use = 0, Charging, Helping, Bypass, Mains, kCount };

// The mean of each kind of reading since the last line. A window in which the charger was plugged in has two of them.
class PowerWindow {
public:
    void note(int kind, double watts) {
        if (kind < 0 || kind >= static_cast<int>(Power::kCount) || !(watts >= 0.0 && watts < 1000.0)) return;
        std::lock_guard lock(mtx_);
        sum_[kind] += watts;
        if (watts > most_[kind]) most_[kind] = watts;
        ++n_[kind];
    }

    // "phone 11.2 W (most 12.0)"; empty when nothing was read. Starts the next window.
    std::string take() {
        std::lock_guard lock(mtx_);
        std::string s;
        for (int k = 0; k < static_cast<int>(Power::kCount); ++k) {
            if (!n_[k]) continue;
            const double mean = sum_[k] / n_[k];
            char b[96];
            switch (static_cast<Power>(k)) {
                case Power::Use: std::snprintf(b, sizeof(b), "phone %.1f W (most %.1f)", mean, most_[k]); break;
                case Power::Charging: std::snprintf(b, sizeof(b), "on the charger, %.1f W into the battery", mean); break;
                case Power::Helping: std::snprintf(b, sizeof(b), "on the charger, %.1f W out of the battery as well", mean); break;
                default: std::snprintf(b, sizeof(b), "on the charger, the battery at rest"); break;
            }
            if (!s.empty()) s += ", then ";
            s += b;
            sum_[k] = most_[k] = 0.0;
            n_[k] = 0;
        }
        return s;
    }

private:
    std::mutex mtx_;
    double sum_[static_cast<int>(Power::kCount)]{};
    double most_[static_cast<int>(Power::kCount)]{};
    uint32_t n_[static_cast<int>(Power::kCount)]{};
};

inline PowerWindow& power() {
    static PowerWindow w;
    return w;
}

// Every whole number of a line, whatever stands between them.
inline std::vector<uint64_t> numbers(const std::string& text) {
    std::vector<uint64_t> v;
    for (const char* p = text.c_str(); *p;) {
        if (*p < '0' || *p > '9') {
            ++p;
            continue;
        }
        char* end = nullptr;
        v.push_back(std::strtoull(p, &end, 10));
        p = end;
    }
    return v;
}

// kgsl's gpu_clock_stats (microseconds spent busy at each power level since the start of the phone) beside
// freq_table_mhz (the levels' clocks): the mean clock while the GPU worked, since the look before.
class ClockWindow {
public:
    // MHz; 0 = the first look, nothing drawn in between, or two lists that do not go together.
    double look(const std::vector<uint64_t>& busy_us, const std::vector<uint64_t>& mhz) {
        const std::vector<uint64_t> before = before_;
        before_ = busy_us;
        if (busy_us.empty() || busy_us.size() != mhz.size() || before.size() != busy_us.size()) return 0.0;
        double time = 0.0, cycles = 0.0;
        for (size_t i = 0; i < mhz.size(); ++i) {
            if (busy_us[i] < before[i]) return 0.0;  // the driver began to count anew
            const double us = static_cast<double>(busy_us[i] - before[i]);
            time += us;
            cycles += us * static_cast<double>(mhz[i]);
        }
        return time > 0.0 ? cycles / time : 0.0;
    }

private:
    std::vector<uint64_t> before_;
};

}  // namespace machlator::gfx::metal::readings
