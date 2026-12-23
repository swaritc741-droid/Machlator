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
// Header only, nothing here touches the system or runs the game's code: the PC test (tests/test_loader/
// run_control_keys_test.py) runs it on the player's copy of the program.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "../../game/code_signature.hpp"

namespace machlator::profiles::control {

// The key manager's three lists of one byte per key, one after another: pressed (and repeated while held), went down,
// went up.
constexpr size_t kKeys = 21;
constexpr size_t kEventsAt = 0x26C;
constexpr size_t kEventBytes = 3 * kKeys;

class KeptEvents {
public:
    // The key manager has run: its lists hold the events of this pass.
    void updated(const uint8_t* manager) {
        for (size_t i = 0; i < kEventBytes; ++i) kept_[i] = kept_[i] || manager[kEventsAt + i] != 0;
        fresh_ = true;
    }

    // A picture begins and its pages are going to look at the lists. True when an event of an earlier pass was put back.
    bool picture(uint8_t* manager) {
        bool any = false;
        for (size_t i = 0; i < kEventBytes; ++i) {
            uint8_t& event = manager[kEventsAt + i];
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
    void forget() { *this = KeptEvents{}; }

    // Put back for the picture that has just begun.
    bool added(size_t i) const { return i < kEventBytes && added_[i]; }

private:
    std::array<bool, kEventBytes> kept_{};
    std::array<bool, kEventBytes> added_{};
    bool fresh_ = false;
};

struct Places {
    std::string missing;        // what was not found; empty = everything below is set
    uint64_t update_call = 0;   // bl <the key manager runs>(manager, a menu is open)
    uint64_t update = 0;
    uint64_t picture_call = 0;  // bl <a picture begins>(renderer, 1, 1), reached only when the last one is finished
    uint64_t picture = 0;
    uint64_t manager = 0;       // address of the pointer to the key manager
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

}  // namespace detail

// `text` = __TEXT,__text, which lies at `text_at`.
inline Places find_places(const uint32_t* text, size_t words, uint64_t text_at) {
    using namespace detail;
    namespace code = game::code;
    Places out;
    code::Found found[kPieceCount];
    code::find(text, words, kPieces, found);
    for (size_t k = 0; k < kPieceCount; ++k) {
        if (found[k].once()) continue;
        out.missing += (out.missing.empty() ? "" : ", ") + std::string(kPieces[k].name) + " (" +
                       std::to_string(found[k].matches) + " matches)";
    }
    if (!out.missing.empty()) return out;
    const auto at = [&](size_t piece, size_t word) { return text_at + 4 * (found[piece].at + word); };
    const auto page = [&](size_t piece, size_t w) { return code::page_address(text, found[piece].at + w, at(piece, w)); };
    const auto goes_to = [&](size_t piece, size_t w) { return code::branch_target(text[found[piece].at + w], at(piece, w)); };
    out.manager = page(kUpdate, kUpdateManager);
    if (out.manager == 0 || out.manager != page(kReader, kReaderManager)) {
        out.missing = "the key manager that both the loop and the pages use";
        return out;
    }
    out.update_call = at(kUpdate, kUpdateCall);
    out.update = goes_to(kUpdate, kUpdateCall);
    out.picture_call = at(kPicture, kPictureCall);
    out.picture = goes_to(kPicture, kPictureCall);
    const uint64_t end = text_at + 4 * words;
    if (out.update < text_at || out.update >= end || out.picture < text_at || out.picture >= end) {
        out.missing = "the functions behind the two calls";
    }
    return out;
}

}  // namespace machlator::profiles::control
