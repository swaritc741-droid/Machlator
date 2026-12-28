// What a pixel shader the GPU stops in must be kept from, found while the game runs. Nothing here knows of Vulkan or of the
// runtime, so it is tested on the PC.
//
// Every shader with a limit on its loops reads that limit from memory (metal_runtime_loop_guard.hpp), and one that is under
// suspicion also reads which of its texture and sampler numbers are taken from the game: the others name the empty texture.
//
// The kernel's driver counts two faults for a draw it stops in (the submission is tried twice) and gives the device up at the
// fourth within two seconds: two stops, and the game is over. So the shader does nothing at all at once, for longer than those
// two seconds, and only then is the next thing tried. A setting that has run for some seconds without a stop is good.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

#include "metal_runtime_loop_guard.hpp"

namespace machlator::gfx::metal::loop_guard {

struct Setting {
    uint32_t limit = kMostTurns;
    uint32_t reads = kAllReads;  // the first so many of its texture and sampler numbers are the game's
    uint32_t skip = kAllReads;   // and this one is not
    bool operator==(const Setting&) const = default;
};

class Search {
public:
    static constexpr int64_t kHoldNs = 2'600'000'000;   // the kernel's two seconds, and what it takes until a stop is seen
    static constexpr int64_t kTrialNs = 4'000'000'000;  // of time in which the shader runs

    enum class Stage : uint32_t {
        kPlain,    // as it is
        kFew,      // 64 turns
        kNone,     // no turn: what is around the loops
        kNoReads,  // none of the game's textures
        kHalf,     // the first `mid` of them
        kOne,      // all but the one that was found
        kFound,
    };

    // The number of texture and sampler numbers it reads by; 0 = built without that choice.
    void set_reads(uint32_t n) {
        if (n == 0 || n == m_n) return;
        const bool first = m_n == 0;
        m_n = n;
        m_hi = std::min(m_hi, n);
        if (!first || m_stage != Stage::kFound) return;
        // Found without that choice, by an earlier run: what is in the loops, or around them, can be told now.
        if (m_trial == Setting{.limit = 0}) begin_reads(kFewTurns);
        if (m_trial == Setting{.limit = kLeaveAtOnce}) begin_reads(0);
    }

    Setting now() const { return m_held_until != 0 ? Setting{.limit = kLeaveAtOnce} : m_trial; }
    bool held() const { return m_held_until != 0; }
    bool found() const { return m_stage == Stage::kFound; }
    bool plain() const { return m_stage == Stage::kPlain; }
    bool hopeless() const { return m_hopeless; }
    const Setting& trial() const { return m_trial; }

    // The GPU stopped in a draw of this shader.
    void stopped(int64_t now) {
        if (held() || m_trial.limit == kLeaveAtOnce) m_hopeless = true;  // it did nothing, and the GPU stopped all the same
        else judge(false);
        hold(now);
    }
    // It stopped in another's: nothing of this shader either until those two seconds are over.
    void hold(int64_t now) {
        m_held_until = now + kHoldNs;
        m_ran_ns = 0;
    }
    // `ran`: pixels of it since the last call, `dt` ago. `turn`: it may be tried (one shader at a time; what is found needs none).
    // True: now() is another one.
    bool tick(int64_t now, int64_t dt, bool ran, bool turn) {
        if (held()) {
            if (now < m_held_until || (!turn && !found())) return false;
            m_held_until = 0;
            return true;
        }
        if (found()) return false;
        if (ran) m_ran_ns += std::min<int64_t>(dt, 200'000'000);
        if (m_ran_ns < kTrialNs) return false;
        m_ran_ns = 0;
        const Setting was = m_trial;
        judge(true);
        return m_trial != was || found();
    }

    // For the log: what the last answer means.
    std::string says() const {
        char s[200];
        switch (m_stage) {
            case Stage::kPlain: return "as it is";
            case Stage::kFew: return "trying it with 64 turns of its loops";
            case Stage::kNone: return "64 turns are not few enough: trying it without its loops";
            case Stage::kNoReads:
                return m_base == 0 ? "it is not in the loops: trying it without them and without the game's textures"
                                   : "it is in the loops: trying them without the game's textures";
            case Stage::kHalf:
                std::snprintf(s, sizeof(s), "it is one of the textures or samplers %u to %u of %u: trying the first %u", m_lo, m_hi - 1, m_n,
                              m_trial.reads);
                return s;
            case Stage::kOne:
                std::snprintf(s, sizeof(s), "it is number %u of its %u textures and samplers: trying all of it but that one", m_trial.skip, m_n);
                return s;
            case Stage::kFound: break;
        }
        if (m_trial == Setting{}) return "it is good as it is";
        if (m_trial.skip != kAllReads) {
            std::snprintf(s, sizeof(s), "FOUND: number %u of its %u textures and samplers. Without it the shader runs", m_trial.skip, m_n);
        } else if (m_trial.reads != kAllReads) {
            std::snprintf(s, sizeof(s), "FOUND: more than one of its %u textures and samplers. With the first %u of them it runs", m_n,
                          m_trial.reads);
        } else {
            std::snprintf(s, sizeof(s), "FOUND: %s",
                          m_trial.limit == kFewTurns ? "its loops run too long. With 64 turns it runs"
                          : m_trial.limit == 0       ? "it is in its loops, and not the textures. Without the loops it runs"
                                                     : "it is outside its loops, and not the textures. The shader draws nothing");
        }
        return s;
    }

    // For the file next to the pipelines: where the next run goes on.
    std::string text() const {
        char s[160];
        std::snprintf(s, sizeof(s), "%u %u %u %u %u %u %u %u", static_cast<uint32_t>(m_stage), m_n, m_lo, m_hi, m_base, m_trial.limit,
                      m_trial.reads, m_trial.skip);
        return s;
    }
    bool read(const char* s) {
        Search r;
        uint32_t stage = 0;
        if (std::sscanf(s, "%u %u %u %u %u %u %u %u", &stage, &r.m_n, &r.m_lo, &r.m_hi, &r.m_base, &r.m_trial.limit, &r.m_trial.reads,
                        &r.m_trial.skip) != 8 || stage > static_cast<uint32_t>(Stage::kFound) || r.m_lo > r.m_hi || r.m_hi > r.m_n) {
            return false;
        }
        r.m_stage = static_cast<Stage>(stage);
        *this = r;
        return true;
    }

private:
    void find(const Setting& s) {
        m_trial = s;
        m_stage = Stage::kFound;
    }
    void begin_reads(uint32_t base) {
        m_base = base;
        if (m_n == 0) return find({.limit = base == 0 ? kLeaveAtOnce : 0u});
        m_stage = Stage::kNoReads;
        m_trial = {.limit = base, .reads = 0};
    }
    void halve() {
        if (m_hi - m_lo <= 1) {
            m_stage = Stage::kOne;
            m_trial = {.skip = m_lo};
            return;
        }
        m_stage = Stage::kHalf;
        m_trial = {.limit = m_base, .reads = m_lo + (m_hi - m_lo) / 2};
    }
    void judge(bool good) {
        switch (m_stage) {
            case Stage::kPlain:
                if (good) return find({});
                m_stage = Stage::kFew;
                m_trial = {.limit = kFewTurns};
                return;
            case Stage::kFew:
                if (good) return find(m_trial);
                m_stage = Stage::kNone;
                m_trial = {.limit = 0};
                return;
            case Stage::kNone: return begin_reads(good ? kFewTurns : 0);
            case Stage::kNoReads:
                if (!good) return find({.limit = m_base == 0 ? kLeaveAtOnce : 0u});
                m_lo = 0;
                m_hi = m_n;
                return halve();
            case Stage::kHalf:
                (good ? m_lo : m_hi) = m_trial.reads;
                return halve();
            case Stage::kOne:
                if (good) return find(m_trial);
                return find({.limit = m_base, .reads = m_lo});
            case Stage::kFound:  // good for a while, not for good
                if (good) return;
                if (m_trial == Setting{}) {
                    m_stage = Stage::kFew;
                    m_trial = {.limit = kFewTurns};
                    return;
                }
                return find({.limit = m_trial.limit == kFewTurns ? 0u : kLeaveAtOnce});
        }
    }

    Stage m_stage = Stage::kPlain;
    Setting m_trial;
    uint32_t m_n = 0, m_lo = 0, m_hi = 0;  // with the first m_lo of the reads it runs, with the first m_hi the GPU stops
    uint32_t m_base = kFewTurns;           // turns of the loops while the reads are tried
    int64_t m_held_until = 0, m_ran_ns = 0;
    bool m_hopeless = false;
};

}  // namespace machlator::gfx::metal::loop_guard
