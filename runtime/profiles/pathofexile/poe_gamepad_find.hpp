#pragma once

// Where Path of Exile and Path of Exile 2 for macOS keep their controller support. The Mac programs hold all of
// it - the settings, the interface for a controller, the skills on its buttons - but its Mac build is compiled with a
// device driver that has no devices and with "a controller can be chosen" answered no. Both places are found by their code
// (game/code_signature.hpp), so an update of the game that leaves them alone changes nothing here, and one that does not
// leaves the game as it is.
//
// Header only, nothing here touches the system or runs the game's code: the PC test (tests/test_loader/
// run_poe_gamepad_test.py) runs it on the player's copy of the program.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "../../game/code_signature.hpp"

namespace machlator::profiles::pathofexile {

// The image as its own code addresses it: mapped addresses in a running game, link addresses in the test.
struct Program {
    uint64_t text_at = 0;            // __TEXT,__text
    const uint32_t* text = nullptr;
    size_t text_words = 0;
    // The pointer stored at an address of the image; 0 when there is none.
    uint64_t (*pointer)(void* ctx, uint64_t at) = nullptr;
    // The UTF-32 text (the Mac's wchar_t) at an address of the image, at most `n` characters.
    std::u32string (*wide)(void* ctx, uint64_t at, size_t n) = nullptr;
    void* ctx = nullptr;
};

// The driver's virtual methods that are replaced, as places in its table.
enum DriverSlot : uint32_t { kDevices = 9, kConnected = 10, kType = 11, kState = 12 };

struct CodeWrite {
    uint64_t at = 0;
    uint32_t expected = 0;
    uint32_t replacement = 0;
};

struct Places {
    std::string missing;             // what was not found; empty = everything below is set
    uint64_t driver_table = 0;       // address of the driver's virtual methods
    uint64_t allocate = 0;           // the game's allocator: (tag, bytes, alignment, 0, 1)
    uint32_t allocate_tag = 0;       // what the game allocates its driver under
    std::array<CodeWrite, 8> code{};
    size_t code_count = 0;           // of them used
};

// Path of Exile 2: how to see that the escape menu is open (poe_menu_handover.hpp says what for).
struct MenuPlaces {
    uint64_t screens = 0;      // where the pointer to the object with all screens is
    uint32_t active = 0;       // in it: first and end of the open ones, 16 bytes each, a pointer first
    uint32_t escape_menu = 0;  // in it: the pointer to the menu
    bool found() const { return screens != 0; }
};

namespace detail {

enum { kModes, kManager, kDriver, kPieceCount };

// Offsets in words from the start of the controller manager's piece, the same in both games.
constexpr size_t kManagerTag = 16;          // mov w0, #tag
constexpr size_t kManagerAllocate = 21;     // bl allocate(tag, 0x108, 0x10, 0, 1)
constexpr size_t kManagerDriverTable = 36;  // adrp + add: the driver's table

// Words of the piece that opens the menu, and of the two functions it calls.
constexpr size_t kOpenMenuScreens = 42;  // calls the function that gives the object with the screens
constexpr size_t kOpenMenuEscape = 44;   // loads the menu from it
constexpr size_t kOpenMenuShow = 71;     // calls the function that shows a screen
constexpr size_t kScreensPage = 5;       // in the first: the object's pointer
constexpr size_t kShowActive = 7;        // in the second: loads the list of open screens

constexpr uint32_t pair_offset(uint32_t w) { return (w >> 15 & 0x3Fu) * 8; }

}  // namespace detail

// A word of the input modes' piece and what it becomes.
struct Change {
    size_t word;
    uint32_t expected, replacement;
};

// One of the two games. The pieces are written down by `run_poe_gamepad_test.py --print`.
struct Build {
    const char* name;
    game::code::Piece pieces[detail::kPieceCount];
    // Offsets in words from the start of the input modes' piece: adrp + add of the texts.
    size_t config_key;    // L"user_input_mode"
    size_t gamepad_text;  // L"gamepad"
    // From the start of the driver's piece: its empty methods.
    size_t devices;       // stp xzr, xzr, [x8]; str xzr, [x8, #0x10]; ret
    size_t connected;     // mov w0, #0; ret
    size_t type;          // mov x0, #0; ret
    size_t state;         // strb wzr, [x8]; strb wzr, [x8, #0x1c]; ret
    size_t choice_changes;  // the first of `changes`: "a controller can be chosen"; the others: "the choice is kept"
    size_t change_count;
    Change changes[8];
};

// Path of Exile, the program of 2026-12-14.
constexpr Build kPathOfExile = {
    "Path of Exile",
    {{"input modes", 103, 47, 0x52800242u, 0x3b660cc52e581952ull},
     {"controller manager", 46, 17, 0x52802101u, 0x74ee7d226979515aull},
     {"controller driver", 90, 14, 0xF9402521u, 0xfdbcebd4e762770cull}},
    14, 60, 76, 79, 81, 83, 3, 8,
    {
        // "Can this input mode be chosen" (cmp w0, #1 ; cset w0, eq ; ret): yes for 1 (mouse and keyboard) and for 2
        // (controller), no for 0 (none) and 3 (touch); the bits of the mode as a Gray code, the lowest one counts.
        //     eor w0, w0, w0, lsr #1 ; and w0, w0, #1 ; ret
        {100, 0x7100041Fu, 0x4A400400u},
        {101, 0x1A9F17E0u, 0x12000000u},
        {102, 0xD65F03C0u, 0xD65F03C0u},
        // The mode the settings name is compared with every name and then answered as 1 all the same. The end of the
        // path that a long name takes has room for the missing answer, 2 when the name has the 7 letters of "gamepad"
        // (the other names have 4, 5 and 18), and goes on through the other path's end.
        //     ldr w8, [sp, #0x10] ; cmp w8, #7 ; cset w0, eq ; add w0, w0, #1 ; b <ldp x29, x30 ...>
        {88, 0x52800020u, 0xB94013E8u},
        {89, 0xA9437BFDu, 0x71001D1Fu},
        {90, 0xA9424FF4u, 0x1A9F17E0u},
        {91, 0x910103FFu, 0x11000400u},
        {92, 0xD65F03C0u, 0x17FFFFF6u},
    }};

// Path of Exile 2, the program of 2026-12-22. It has a fifth mode, 4 (the keys WASD), and its question "can this mode be
// chosen" lies right behind the reader of the setting.
constexpr Build kPathOfExile2 = {
    "Path of Exile 2",
    {{"input modes", 142, 48, 0x52800242u, 0x98427a9ca9dcc744ull},
     {"controller manager", 46, 17, 0x52802101u, 0x7e8d11e3790c701aull},
     {"controller driver", 98, 14, 0xF9402521u, 0xd3274d29c8310e51ull}},
    14, 61, 84, 87, 89, 91, 3, 7,
    {
        // It makes the list {1, 4}, looks the mode up in it and frees the list (cmp x8, #2 ; cset w19, ne ; bl free ;
        // mov x0, x19). Now the bits 1, 2 and 4 of a number are the modes that can be chosen.
        //     mov w8, #0b10110 ; lsr w19, w8, w19 ; bl free ; and w0, w19, #1
        {135, 0xF100091Fu, 0x528002C8u},
        {136, 0x1A9F07F3u, 0x1AD32513u},
        {138, 0xAA1303E0u, 0x12000260u},
        // The reader compares the setting with "gamepad" and "touch" and forgets the result. "touch" is not offered, so
        // its place takes the missing answer.
        //     b.ne <"wasd"> ... cbnz w0, <"wasd"> ; mov w19, #2 ; b <the end>
        {57, 0x54000101u, 0x540002C1u},
        {65, 0x39407FE9u, 0x350001C0u},
        {66, 0x13001D28u, 0x52800053u},
        {67, 0xF9400BEAu, 0x1400001Eu},
    }};

constexpr game::code::Piece kOpenMenu2[1] = {{"the menu", 72, 7, 0x394C6268u, 0x7e3772d7c8f031aeull}};

inline MenuPlaces find_menu(const Program& p) {
    using namespace detail;
    namespace code = game::code;
    code::Found found[1];
    code::find(p.text, p.text_words, kOpenMenu2, found);
    if (!found[0].once()) return {};
    const size_t open = found[0].at;
    const auto target = [&](size_t word) -> size_t {
        const uint64_t to = code::branch_target(p.text[open + word], p.text_at + 4 * (open + word));
        const uint64_t at = (to - p.text_at) / 4;
        return to >= p.text_at && at + 16 < p.text_words ? static_cast<size_t>(at) : 0;
    };
    const size_t screens = target(kOpenMenuScreens), show = target(kOpenMenuShow);
    constexpr uint32_t kPairOffset = 0x3Fu << 15;
    const uint32_t escape = p.text[open + kOpenMenuEscape];
    if (!screens || !show || (p.text[show + kShowActive] & ~kPairOffset) != 0xA9C026A8u ||
        (escape & ~kPairOffset) != 0xA9402109u) {
        return {};
    }
    MenuPlaces out;
    out.screens = code::page_address(p.text, screens + kScreensPage, p.text_at + 4 * (screens + kScreensPage));
    out.active = pair_offset(p.text[show + kShowActive]);
    out.escape_menu = pair_offset(escape);
    return out;
}

inline Places find_places(const Program& p, const Build& build) {
    using namespace detail;
    namespace code = game::code;
    Places out;
    code::Found found[kPieceCount];
    code::find(p.text, p.text_words, build.pieces, found);
    for (size_t k = 0; k < kPieceCount; ++k) {
        if (found[k].once()) continue;
        out.missing += (out.missing.empty() ? "" : ", ") + std::string(build.pieces[k].name) + " (" +
                       std::to_string(found[k].matches) + " matches)";
    }
    if (!out.missing.empty()) return out;

    const auto at = [&](size_t piece, size_t word) { return p.text_at + 4 * (found[piece].at + word); };
    const auto word = [&](size_t piece, size_t w) { return p.text[found[piece].at + w]; };
    const auto page = [&](size_t piece, size_t w) {
        return code::page_address(p.text, found[piece].at + w, at(piece, w));
    };
    // The hash leaves out what the addresses point at: read it.
    if (p.wide(p.ctx, page(kModes, build.config_key), 16) != U"user_input_mode" ||
        p.wide(p.ctx, page(kModes, build.gamepad_text), 8) != U"gamepad") {
        out.missing = "the names of the input modes";
        return out;
    }
    out.driver_table = page(kManager, kManagerDriverTable);
    const uint64_t devices = p.pointer(p.ctx, out.driver_table + 8 * kDevices);
    if (devices != at(kDriver, build.devices) ||
        p.pointer(p.ctx, out.driver_table + 8 * kConnected) != at(kDriver, build.connected) ||
        p.pointer(p.ctx, out.driver_table + 8 * kType) != at(kDriver, build.type) ||
        p.pointer(p.ctx, out.driver_table + 8 * kState) != at(kDriver, build.state)) {
        out.missing = "the driver's methods in their table";
        return out;
    }
    out.allocate = code::branch_target(word(kManager, kManagerAllocate), at(kManager, kManagerAllocate));
    out.allocate_tag = word(kManager, kManagerTag) >> 5 & 0xFFFFu;

    for (size_t i = 0; i < build.change_count; ++i) {
        const Change& c = build.changes[i];
        out.code[i] = {at(kModes, c.word), c.expected, c.replacement};
    }
    out.code_count = build.change_count;
    for (size_t i = 0; i < build.change_count; ++i) {
        if (word(kModes, build.changes[i].word) != build.changes[i].expected) {
            out.missing = "the words to change";
            return out;
        }
    }
    return out;
}

}  // namespace machlator::profiles::pathofexile
