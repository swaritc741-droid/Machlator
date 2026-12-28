// What the phone says of itself between two "Device state" lines (every 10 s): the watts the launcher works out of the
// battery (HudPower.kt, every 2 s) and the GPU's clock out of the kernel driver's own books. Pure arithmetic and text, no
// files and no Vulkan here (tests/test_metal_logic/device_readings_test.cpp).
#pragma once

#include <algorithm>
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

// The clock measured by ourselves, for phones that let no app read it: shaders/clock_probe.comp runs with few turns and with
// many (metal_runtime_gpu_clock.inl), and what the second run took more is so many operations.
constexpr uint32_t kProbeOps = 512, kProbeFew = 4, kProbeMany = 44;
// Cycles an operation costs with its part of the loop, on Adreno 8xx. From an Adreno 825 (Oppo PLE110, 2026-12-27) whose
// levels are known: 610, 651, 722, 825, 991, 1040 and 1087 operations a microsecond on Turnip at 644, 688, 763, 873, 1050, 1100
// and 1150 MHz, 1120 on Qualcomm's driver at 1150.
constexpr double kProbeCyclesTurnip = 1.0573, kProbeCyclesQualcomm = 1.0268;

// MHz; 0 for what is no clock of a graphics chip (another program's work came in between).
inline double probe_mhz(double few_ns, double many_ns, double cycles) {
    const double us = (many_ns - few_ns) / 1000.0;
    const double mhz = us > 0.0 ? kProbeOps * (kProbeMany - kProbeFew) * cycles / us : 0.0;
    return mhz >= 50.0 && mhz <= 3000.0 ? mhz : 0.0;
}

// What was measured since the HUD and since the log last looked. Not for two threads at once.
class MeasuredClock {
public:
    void note(double mhz) {
        if (!(mhz > 0.0)) return;
        for (std::vector<double>* v : {&hud_, &log_}) {
            if (v->size() < 256) v->push_back(mhz);
        }
    }
    // MHz in tens, the middle one: a run that something interrupted does not count. 0 = nothing measured.
    uint32_t recent() {
        const double m = at(hud_, 0.5);
        hud_.clear();
        return static_cast<uint32_t>(m / 10.0 + 0.5) * 10;
    }
    // "measured 810 MHz, mostly 640 - 1150"; empty when nothing was.
    std::string line() {
        if (log_.empty()) return {};
        double sum = 0.0;
        for (const double m : log_) sum += m;
        char b[96];
        std::snprintf(b, sizeof(b), "measured %.0f MHz, mostly %.0f - %.0f", sum / static_cast<double>(log_.size()), at(log_, 0.1),
                      at(log_, 0.9));
        log_.clear();
        return b;
    }

private:
    static double at(std::vector<double> v, double part) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[static_cast<size_t>(part * static_cast<double>(v.size() - 1) + 0.5)];
    }
    std::vector<double> hud_, log_;
};

}  // namespace machlator::gfx::metal::readings

namespace machlator::gfx::metal {
// The HUD's question, once a second: MHz since the last one, 0 = not known. Asking is what keeps the measurement going.
uint32_t measured_gpu_clock_mhz();
}  // namespace machlator::gfx::metal
