#pragma once

// Control Ultimate Edition: presses of a button lost in the menus that open from the game's world (conversations, control
// points), from the game's own code (2026-12-22).
//
// The game's loop reads the controller, turns the buttons into menu events (the key manager: "OnSelect", "OnCancel" ...)
// and then draws a picture, but only when the picture before it is finished; otherwise the loop goes on without one. The
// pages take the events while a picture is prepared, and an event lives until the key manager runs again, that is for one
// pass of the loop. In the start and pause menus every pass has a picture. In the world the loop runs at its own 60 passes a
// second, so at 30 pictures a second every other pass has none, and what was pressed in such a pass is gone. The world's
// own step takes the same turns, so it can be the same half every time: thirty presses in a row did nothing.
//
// The events of passes without a picture are kept here and put back when the next picture begins. With a picture in every
// pass nothing is different.
//
// The places are first looked for as they are in the build that was read. Version 1.371 of the program (three players' logs)
// has the loop's piece unchanged and the other two not: there they are found by what they do, and the lists' offsets are
// read from the code: from the function that reads all three and what the key manager's own turn stores, or - in 1.371
// nothing reads all three - from the page that asks for one key after another (pressed_read).
//
// Header only, nothing here touches the system or runs the game's code: the PC test (tests/test_loader/
// run_control_keys_test.py) runs it on the player's copy of the program.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../../game/code_signature.hpp"

namespace machlator::profiles::control {

// The key manager's three lists of one byte per key, one after another: pressed (and repeated while held), went down,
// went up. After them, in the same form: is held. The numbers are those of the build that was read. Where only the first
// list is known, `count` is 1 and `keys` the ones the pages are seen to ask for.
struct Lists {
    size_t at = 0x26C;
    size_t keys = 21;
    size_t count = 3;

    size_t bytes() const { return count * keys; }
};
constexpr size_t kMaxKeys = 32;

class KeptEvents {
public:
    KeptEvents() = default;
    explicit KeptEvents(const Lists& lists) : lists_(lists) {}

    // The key manager has run: its lists hold the events of this pass.
    void updated(const uint8_t* manager) {
        for (size_t i = 0; i < lists_.bytes(); ++i) kept_[i] = kept_[i] || manager[lists_.at + i] != 0;
        fresh_ = true;
    }

    // A picture begins and its pages are going to look at the lists. True when an event of an earlier pass was put back.
    bool picture(uint8_t* manager) {
        bool any = false;
        for (size_t i = 0; i < lists_.bytes(); ++i) {
            uint8_t& event = manager[lists_.at + i];
            if (!fresh_) {
                // The key manager has not run since the last picture (no menu is open): what was put back is not told twice.
                if (added_[i]) event = 0;
                added_[i] = false;
                continue;
            }
            added_[i] = kept_[i] && event == 0;
            if (added_[i]) event = 1;
            any = any || added_[i];
            kept_[i] = false;
        }
        fresh_ = false;
        return any;
    }

    // The key manager is gone.
    void forget() { *this = KeptEvents{lists_}; }

    // Put back for the picture that has just begun.
    bool added(size_t i) const { return i < lists_.bytes() && added_[i]; }
    const Lists& lists() const { return lists_; }

private:
    Lists lists_;
    std::array<bool, 3 * kMaxKeys> kept_{};
    std::array<bool, 3 * kMaxKeys> added_{};
    bool fresh_ = false;
};

struct Places {
    std::string missing;        // what was not found; empty = everything below is set
    uint64_t update_call = 0;   // bl <the key manager runs>(manager, a menu is open)
    uint64_t update = 0;
    uint64_t picture_call = 0;  // bl <a picture begins>(renderer, 1, 1), reached only when the last one is finished
    uint64_t picture = 0;
    uint64_t manager = 0;       // address of the pointer to the key manager
    Lists lists;                // where the key manager has its lists
    bool by_meaning = false;    // a piece was found by what it does, not as it was written down
};

namespace detail {

enum { kUpdate, kPicture, kReader, kPieceCount };

// Offsets in words from the start of each piece.
constexpr size_t kUpdateManager = 11;  // adrp + add: the pointer to the key manager
constexpr size_t kUpdateCall = 15;     // bl: it runs
constexpr size_t kPictureCall = 27;    // bl: a picture begins
constexpr size_t kReaderManager = 6;   // adrp + add: the same pointer, in the function by which a page takes the events

// Written down by `run_control_keys_test.py --print` from the program of 19882000 bytes.
constexpr game::code::Piece kPieces[kPieceCount] = {
    {"the key manager's turn", 16, 14, 0x394C9661u, 0x932536f829e55ea2ull},
    {"the start of a picture", 30, 23, 0x37001260u, 0x53b3179e893bcfd8ull},
    {"a page takes the events", 45, 11, 0xF108029Fu, 0xa368ce95e28e531cull},
};

constexpr uint32_t imm12(uint32_t w) { return w >> 10 & 0xFFFu; }
constexpr uint32_t base_of(uint32_t w) { return w >> 5 & 31u; }
constexpr bool is_bl(uint32_t w) { return (w & 0xFC000000u) == 0x94000000u; }
constexpr bool is_move_from(uint32_t w, uint32_t to) { return (w & 0xFFE0FFFFu) == (0xAA0003E0u | to); }  // mov Xto, Xm
constexpr bool is_ldrb(uint32_t w) { return (w & 0xFFC00000u) == 0x39400000u; }   // ldrb Wt, [Xn, #imm]
constexpr bool is_strb(uint32_t w) { return (w & 0xFFC00000u) == 0x39000000u; }   // strb Wt, [Xn, #imm]

// How far (in words) CBZ / TBNZ go.
constexpr int64_t cbz_words(uint32_t w) { return static_cast<int64_t>(static_cast<uint64_t>(w >> 5 & 0x7FFFFu) << 45) >> 45; }
constexpr int64_t tbz_words(uint32_t w) { return static_cast<int64_t>(static_cast<uint64_t>(w >> 5 & 0x3FFFu) << 50) >> 50; }

// The start of a picture by what it does: "leave if the last picture is not finished; if (!begin(renderer, true, true))
// leave" with both leaving to one place. True when the call at words[i] is that `begin`.
inline bool begins_picture(const uint32_t* text, size_t words, size_t i) {
    if (i < 5 || i + 1 >= words || !is_bl(text[i]) || !is_bl(text[i - 5])) return false;
    if ((text[i - 4] & 0xFFF8001Fu) != 0x37000000u) return false;  // tbnz w0, #0
    if ((text[i + 1] & 0xFF00001Fu) != 0x34000000u) return false;  // cbz w0
    const int64_t leave = tbz_words(text[i - 4]) - 4;
    if (leave <= 1 || leave != 1 + cbz_words(text[i + 1])) return false;
    bool renderer = false, a = false, b = false;
    for (size_t k = i - 3; k < i; ++k) {
        renderer = renderer || is_move_from(text[k], 0);
        a = a || text[k] == 0x52800021u;  // mov w1, #1
        b = b || text[k] == 0x52800022u;  // mov w2, #1
    }
    return renderer && a && b;
}

// The calls that begin a picture in the functions that the loop calls after the key manager's turn at words[turn].
inline std::set<size_t> picture_calls(const uint32_t* text, size_t words, size_t turn) {
    constexpr size_t kLoop = 768, kFunction = 160;
    std::set<size_t> calls;
    for (size_t i = turn + 1; i < words && i < turn + kLoop; ++i) {
        if (!is_bl(text[i])) continue;
        const uint64_t to = game::code::branch_target(text[i], 4 * static_cast<uint64_t>(i)) / 4;  // as an index; far away: >= words
        for (uint64_t k = to; k < words && k < to + kFunction; ++k) {
            if (begins_picture(text, words, static_cast<size_t>(k))) calls.insert(static_cast<size_t>(k));
        }
    }
    return calls;
}

// Whether the ADRP at words[i] and the instruction after it use the variable at `address`: its address or its value.
inline bool uses_variable(const uint32_t* text, size_t i, uint64_t pc, uint64_t address) {
    const uint32_t adrp = text[i], next = text[i + 1];
    if ((adrp & 0x9F000000u) != 0x90000000u || base_of(next) != (adrp & 31u)) return false;
    if (game::code::page_address(text, i, pc) == address) return true;
    if ((next & 0xFFC00000u) != 0xF9400000u) return false;  // ldr Xt, [Xn, #imm]
    const uint32_t zero = 0x91000000u | (next & 0x3FFu);    // the page alone, by the same arithmetic
    const uint32_t pair[2] = {adrp, zero};
    return game::code::page_address(pair, 0, pc) + 8ull * imm12(next) == address;
}

// The lists as a page reads them: after the pointer to the key manager three byte loads at even distances.
inline bool lists_read(const uint32_t* text, size_t words, size_t at, Lists& out) {
    constexpr size_t kFunction = 48;
    constexpr uint32_t kFirst = 0x100;  // behind the key codes and the table of names
    std::vector<uint32_t> loads;
    for (size_t k = at + 2; k < words && k < at + kFunction; ++k) {
        if (is_ldrb(text[k]) && imm12(text[k]) >= kFirst) loads.push_back(imm12(text[k]));
    }
    if (loads.size() != 3 || loads[1] <= loads[0] || loads[2] - loads[1] != loads[1] - loads[0]) return false;
    out.at = loads[0];
    out.keys = loads[1] - loads[0];
    return out.keys >= 8 && out.keys <= kMaxKeys;
}

// The key manager's turn at words[update] stores what those lists say: a "held" byte for every key behind them, some "went
// down" and "went up" bytes in the second and the third, and the held ones are copied to the start of the first.
inline bool lists_stored(const uint32_t* text, size_t words, size_t update, const Lists& lists) {
    constexpr size_t kStart = 16, kFunction = 480, kSome = 3;
    uint32_t self = 32;
    for (size_t k = update; k < words && k < update + kStart && self == 32; ++k) {
        if ((text[k] & 0xFFFFFFE0u) == 0xAA0003E0u) self = text[k] & 31u;  // mov Xself, x0
    }
    if (self == 32) return false;
    std::set<uint32_t> stores;
    bool copied = false;
    for (size_t k = update; k < words && k < update + kFunction; ++k) {
        if (is_strb(text[k]) && base_of(text[k]) == self) stores.insert(imm12(text[k]));
        copied = copied || (game::code::is_add_imm(text[k]) && base_of(text[k]) == self && imm12(text[k]) == lists.at);
    }
    const auto within = [&](size_t list) {
        size_t n = 0;
        for (size_t key = 0; key < lists.keys; ++key) n += stores.count(static_cast<uint32_t>(lists.at + list * lists.keys + key));
        return n;
    };
    return copied && within(1) >= kSome && within(2) >= kSome && within(3) == lists.keys;
}

// The lists as the key manager's turn at words[update] alone has them: one place and one length for which lists_stored() says
// yes. False: none or several.
inline bool lists_of_turn(const uint32_t* text, size_t words, size_t update, Lists& out) {
    constexpr size_t kFunction = 480;
    std::set<uint32_t> starts;
    for (size_t k = update; k < words && k < update + kFunction; ++k) {
        if (game::code::is_add_imm(text[k]) && imm12(text[k]) >= 0x100) starts.insert(imm12(text[k]));
    }
    size_t matches = 0;
    for (const uint32_t at : starts) {
        for (size_t keys = 8; keys <= kMaxKeys; ++keys) {
            Lists lists;
            lists.at = at;
            lists.keys = keys;
            if (!lists_stored(text, words, update, lists)) continue;
            out = lists;
            ++matches;
        }
    }
    return matches == 1;
}

// The page's function that turns events into the page's own ("OnNavigateUp" ...): behind the pointer to the key manager at
// words[at] it reads the pressed bytes one by one and does something for each that is set. True: at least five different
// ones lie close together; `out` is the first list from the lowest to the highest of them.
inline bool pressed_read(const uint32_t* text, size_t words, size_t at, Lists& out) {
    constexpr size_t kFunction = 48, kSome = 5;
    std::set<uint32_t> asked;
    for (size_t k = at + 2; k + 2 < words && k < at + kFunction; ++k) {
        if (!is_ldrb(text[k]) || imm12(text[k]) < 0x100) continue;
        const uint32_t w = text[k] & 31u, next = text[k + 1];
        const bool zero = (next & 0xFE00001Fu) == (0x34000000u | w);                                       // cbz / cbnz Ww
        const bool one = next == (0x7100041Fu | w << 5) && (text[k + 2] & 0xFF00001Eu) == 0x54000000u;  // cmp Ww, #1; b.eq / b.ne
        if (!zero && !one) return false;
        asked.insert(imm12(text[k]));
    }
    if (asked.size() < kSome || *asked.rbegin() - *asked.begin() >= kMaxKeys) return false;
    out.at = *asked.begin();
    out.keys = *asked.rbegin() - *asked.begin() + 1;
    out.count = 1;
    return true;
}

}  // namespace detail

// What a log needs of a build whose places are not found: the machine code of the few places that look like them.
// `turn`: the index of the key manager's turn, when that much is known; its whole code comes last.
inline std::vector<std::string> looks_like_them(const uint32_t* text, size_t words, uint64_t text_at, uint64_t manager,
                                                size_t turn = SIZE_MAX) {
    using namespace detail;
    constexpr size_t kPerLine = 12, kTurn = 480;
    size_t room = 24;  // lines
    std::vector<std::string> out;
    const auto add = [&](const char* what, size_t from, size_t count) {
        for (size_t line = 0; line < count && out.size() < room && from + line < words; line += kPerLine) {
            char text8[16];
            std::snprintf(text8, sizeof(text8), "%llx", static_cast<unsigned long long>(text_at + 4 * (from + line)));
            std::string s = std::string(what) + " " + text8 + ":";
            for (size_t k = from + line; k < from + line + kPerLine && k < words; ++k) {
                std::snprintf(text8, sizeof(text8), " %08x", text[k]);
                s += text8;
            }
            out.push_back(std::move(s));
        }
    };
    for (size_t i = 0; i + 1 < words; ++i) {
        if (manager != 0 && uses_variable(text, i, text_at + 4 * i, manager)) {
            size_t bytes = 0;
            for (size_t k = i; k < words && k < i + 48; ++k) bytes += is_ldrb(text[k]) && imm12(text[k]) >= 0x100;
            if (bytes >= 2) add("pointer", i, 48);
        }
        if (i >= 12 && is_bl(text[i]) && text[i - 1] == 0x52800022u && text[i - 2] == 0x52800021u) add("call", i - 6, 12);
    }
    if (turn < words) {
        room = out.size() + kTurn / kPerLine;
        add("turn", turn, kTurn);
    }
    return out;
}

// `text` = __TEXT,__text, which lies at `text_at`.
inline Places find_places(const uint32_t* text, size_t words, uint64_t text_at) {
    using namespace detail;
    namespace code = game::code;
    Places out;
    code::Found found[kPieceCount];
    code::find(text, words, kPieces, found);
    const auto missing = [&](size_t piece, size_t matches) {
        out.missing += (out.missing.empty() ? "" : ", ") + std::string(kPieces[piece].name) + " (" + std::to_string(matches) + " matches)";
    };
    const auto at = [&](size_t piece, size_t word) { return text_at + 4 * (found[piece].at + word); };
    const auto page = [&](size_t piece, size_t w) { return code::page_address(text, found[piece].at + w, at(piece, w)); };
    const auto goes_to = [&](size_t piece, size_t w) { return code::branch_target(text[found[piece].at + w], at(piece, w)); };
    if (!found[kUpdate].once()) {
        missing(kUpdate, found[kUpdate].matches);
        return out;
    }
    const uint64_t end = text_at + 4 * words;
    out.manager = page(kUpdate, kUpdateManager);
    out.update_call = at(kUpdate, kUpdateCall);
    out.update = goes_to(kUpdate, kUpdateCall);
    if (out.manager == 0 || out.update < text_at || out.update >= end) {
        out.missing = "the key manager behind its turn";
        return out;
    }
    if (found[kPicture].once()) {
        out.picture_call = at(kPicture, kPictureCall);
        out.picture = goes_to(kPicture, kPictureCall);
    } else {
        const std::set<size_t> calls = picture_calls(text, words, found[kUpdate].at + kUpdateCall);
        if (calls.size() == 1) {
            out.picture_call = text_at + 4 * *calls.begin();
            out.picture = code::branch_target(text[*calls.begin()], out.picture_call);
            out.by_meaning = true;
        } else {
            missing(kPicture, calls.size());
        }
    }
    if (found[kReader].once()) {
        if (out.manager != page(kReader, kReaderManager)) out.missing = "the key manager that both the loop and the pages use";
    } else {
        const size_t turn = static_cast<size_t>((out.update - text_at) / 4);
        std::set<std::pair<size_t, size_t>> seen, asked;
        for (size_t i = 0; i + 1 < words; ++i) {
            if (!uses_variable(text, i, text_at + 4 * i, out.manager)) continue;
            Lists lists;
            if (lists_read(text, words, i, lists) && lists_stored(text, words, turn, lists)) seen.insert({lists.at, lists.keys});
            if (pressed_read(text, words, i, lists)) asked.insert({lists.at, lists.keys});
        }
        Lists stored;
        if (seen.size() == 1) {
            out.lists.at = seen.begin()->first;
            out.lists.keys = seen.begin()->second;
            out.by_meaning = true;
        } else if (seen.empty() && asked.size() == 1) {
            out.lists.at = asked.begin()->first;
            out.lists.keys = asked.begin()->second;
            out.lists.count = 1;
            // All three lists when the turn says where they are and this page reads the first of them.
            if (lists_of_turn(text, words, turn, stored) && stored.at == out.lists.at && out.lists.keys <= stored.keys) out.lists = stored;
            out.by_meaning = true;
        } else {
            missing(kReader, seen.empty() ? asked.size() : seen.size());
        }
    }
    if (!out.missing.empty()) return out;
    if (out.picture < text_at || out.picture >= end) {
        out.missing = "the functions behind the two calls";
    }
    return out;
}

}  // namespace machlator::profiles::control
