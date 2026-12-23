#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace machlator::game::tpidrro {

// The TPIDRRO_EL0 reads of an image rewritten where they are, for when no stub pool can be placed in branch reach:
// Cronos' 4 reads at +155 MiB of its 380-MiB image have their whole +-128-MiB window inside the image's own
// reservation (R2 tombstone, 20261220). macOS code reads the register for one value only, the thread's identity, as
// "mrs Xt, TPIDRRO_EL0 ... ldr Xt, [Xt]" (slot 0 of the TSD table). Bionic keeps a value as good one slot further:
// TLS_SLOT_THREAD_ID ([TPIDR_EL0 + 8]) is the thread's pthread_internal_t, set for every thread before it runs, never
// zero, unique while the thread lives. So the read becomes "mrs Xt, TPIDR_EL0" and its load "ldr Xt, [Xt, #8]", two
// words in place and no memory. The value is not the TSD table's address the stubs give: an image is rewritten one way
// or the other, never both, and only code that reads TPIDRRO_EL0 itself ever sees it.
//
// A load is rewritten only when it is proven to take its register from the read alone: it is reached from the read by
// straight-line code that does not mention the register, or it is the first word of a function (an outlined
// fragment, behind at most two branch islands) that nothing but such reads calls. Every branch of the image is checked
// against those words; a read that is not proven leaves the whole image as it was.

constexpr uint32_t kMrsTpidrro = 0xD53BD060u;  // | t
constexpr uint32_t kMrsTpidr = 0xD53BD040u;    // | t
inline uint32_t ldr_slot0(uint32_t t) { return 0xF9400000u | (t << 5) | t; }  // ldr Xt, [Xt]
inline uint32_t ldr_slot1(uint32_t t) { return 0xF9400400u | (t << 5) | t; }  // ldr Xt, [Xt, #8]

struct Range {
    uintptr_t begin, end;  // addresses of instruction words, end exclusive
};

struct Patch {
    uintptr_t addr;
    uint32_t expected, replacement;
};

struct Result {
    bool ok = false;
    std::vector<Patch> patches;
    size_t loads = 0, dead = 0, outlined = 0;
    uintptr_t failed_site = 0;  // the first read that could not be proven
    const char* why = nullptr;
};

namespace detail {

inline bool is_b(uint32_t w) { return (w & 0xFC000000u) == 0x14000000u; }
inline bool is_bl(uint32_t w) { return (w & 0xFC000000u) == 0x94000000u; }
inline bool is_bcond(uint32_t w) { return (w & 0xFF000010u) == 0x54000000u; }
inline bool is_cb(uint32_t w) { return (w & 0x7E000000u) == 0x34000000u; }
inline bool is_tb(uint32_t w) { return (w & 0x7E000000u) == 0x36000000u; }
inline bool is_ret_or_br(uint32_t w) { return (w & 0xFFFFFC1Fu) == 0xD65F0000u || (w & 0xFFFFFC1Fu) == 0xD61F0000u; }
inline bool ends_flow(uint32_t w) { return is_b(w) || is_ret_or_br(w) || (w & 0xFFE0001Fu) == 0xD4200000u; }  // brk

inline int64_t sext(uint64_t v, unsigned bits) { return static_cast<int64_t>(v << (64 - bits)) >> (64 - bits); }

// The target of a pc-relative branch, 0 for any other word.
inline uintptr_t branch_target(uintptr_t at, uint32_t w) {
    if (is_b(w) || is_bl(w)) return at + static_cast<uintptr_t>(sext(w & 0x03FFFFFFu, 26) * 4);
    if (is_bcond(w) || is_cb(w)) return at + static_cast<uintptr_t>(sext((w >> 5) & 0x7FFFFu, 19) * 4);
    if (is_tb(w)) return at + static_cast<uintptr_t>(sext((w >> 5) & 0x3FFFu, 14) * 4);
    return 0;
}

// Whether any register field of the word could name Xt. Immediates overlap the fields, so this says yes more often
// than needed; a yes only gives up on a read, never misproves one.
inline bool may_mention(uint32_t w, uint32_t t) {
    return (w & 31u) == t || ((w >> 5) & 31u) == t || ((w >> 10) & 31u) == t || ((w >> 16) & 31u) == t;
}

class Prover {
public:
    explicit Prover(const std::vector<Range>& text) : text_(text) {}

    bool word(uintptr_t a, uint32_t& w) const {
        for (const Range& r : text_) {
            if (a >= r.begin && a + 4 <= r.end && (a & 3u) == 0) {
                w = *reinterpret_cast<const uint32_t*>(a);
                return true;
            }
        }
        return false;
    }

    // Words that may be entered only from the listed branches (and, with fallthrough false, not from the word before).
    struct Guard {
        std::vector<uintptr_t> sources;
        bool fallthrough = false;
    };
    std::unordered_map<uintptr_t, Guard> guards;
    std::vector<uintptr_t> loads;  // words holding ldr Xt, [Xt] to rewrite
    std::vector<uint32_t> load_regs;
    bool outlined = false;

    void guard(uintptr_t a, uintptr_t source, bool fallthrough) {
        Guard& g = guards[a];
        if (source) g.sources.push_back(source);
        g.fallthrough = g.fallthrough || fallthrough;
    }

    void add_load(uintptr_t a, uint32_t t) {
        if (std::find(loads.begin(), loads.end(), a) != loads.end()) return;
        loads.push_back(a);
        load_regs.push_back(t);
    }

    // Follows the value of Xt from the word at p. True when every path either loads slot 0 (recorded) or leaves Xt
    // unused. *consumed tells whether a load was found on this path.
    bool follow(uintptr_t p, uint32_t t, int depth, bool* consumed) {
        constexpr int kWindow = 12;
        std::vector<uintptr_t> straight;
        for (int k = 0; k < kWindow; ++k, p += 4) {
            uint32_t w;
            if (!word(p, w)) return false;
            straight.push_back(p);
            if (w == ldr_slot0(t)) {
                for (uintptr_t s : straight) guard(s, 0, true);
                add_load(p, t);
                *consumed = true;
                return true;
            }
            if (is_ret_or_br(w)) return ((w >> 5) & 31u) != t;
            if (is_bl(w) || is_b(w)) {
                uintptr_t from = p;
                uintptr_t to = branch_target(p, w);
                const bool call = is_bl(w);
                uint32_t tw;
                for (int hop = 0; hop < 3; ++hop) {  // branch islands of the linker: "b target" words
                    if (!word(to, tw)) return false;
                    if (tw == ldr_slot0(t) || !is_b(tw) || hop == 2) break;
                    guard(to, from, false);
                    from = to;
                    to = branch_target(to, tw);
                }
                if (!call || tw != ldr_slot0(t)) return false;
                for (uintptr_t s : straight) guard(s, 0, true);
                guard(to, from, false);
                add_load(to, t);
                outlined = true;
                *consumed = true;
                return true;
            }
            if (is_bcond(w) || is_cb(w) || is_tb(w)) {
                if (depth > 0 || ((is_cb(w) || is_tb(w)) && (w & 31u) == t)) return false;
                bool taken_consumed = false;
                const uintptr_t to = branch_target(p, w);
                if (!follow(to, t, depth + 1, &taken_consumed)) return false;
                if (taken_consumed) {
                    // the taken path's own words were guarded as fallthrough; its first word is entered by this branch
                    Guard& g = guards[to];
                    g.fallthrough = false;
                    g.sources.push_back(p);
                    for (uintptr_t s : straight) guard(s, 0, true);
                }
                continue;
            }
            if (may_mention(w, t)) return false;
        }
        return false;
    }

    // Checks every branch of the image against the guarded words.
    const char* check(const std::vector<Range>& all_code) const {
        for (const auto& [a, g] : guards) {
            if (g.fallthrough) continue;
            uint32_t prev;
            if (!word(a - 4, prev) || !ends_flow(prev)) return "a guarded word can be reached by falling through";
        }
        for (const Range& r : all_code) {
            for (uintptr_t p = r.begin; p + 4 <= r.end; p += 4) {
                const uint32_t w = *reinterpret_cast<const uint32_t*>(p);
                const uintptr_t to = branch_target(p, w);
                if (!to) continue;
                auto it = guards.find(to);
                if (it == guards.end()) continue;
                const auto& src = it->second.sources;
                if (std::find(src.begin(), src.end(), p) == src.end()) return "another branch enters a rewritten load";
            }
        }
        return nullptr;
    }

private:
    const std::vector<Range>& text_;
};

}  // namespace detail

// sites: addresses of "mrs Xt, TPIDRRO_EL0" words (Xt below x30), inside text.
inline Result plan_in_place(const std::vector<uintptr_t>& sites, const std::vector<Range>& text) {
    Result res;
    detail::Prover pr(text);
    for (uintptr_t s : sites) {
        uint32_t w;
        if (!pr.word(s, w) || (w & 0xFFFFFFE0u) != kMrsTpidrro) {
            res.failed_site = s;
            res.why = "not a TPIDRRO_EL0 read";
            return res;
        }
        const uint32_t t = w & 31u;
        const bool was_outlined = pr.outlined;
        pr.outlined = false;
        bool consumed = false;
        if (!pr.follow(s + 4, t, 0, &consumed)) {
            res.failed_site = s;
            res.why = "the read's value could not be followed to its load";
            return res;
        }
        if (!consumed) ++res.dead;
        if (pr.outlined) ++res.outlined;
        pr.outlined = was_outlined || pr.outlined;
        res.patches.push_back({s, w, kMrsTpidr | t});
    }
    if (const char* why = pr.check(text)) {
        res.why = why;
        return res;
    }
    for (size_t i = 0; i < pr.loads.size(); ++i) {
        const uint32_t t = pr.load_regs[i];
        res.patches.push_back({pr.loads[i], ldr_slot0(t), ldr_slot1(t)});
    }
    res.loads = pr.loads.size();
    res.ok = true;
    return res;
}

}  // namespace machlator::game::tpidrro
