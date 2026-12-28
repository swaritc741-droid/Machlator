// runtime/game/code_signature.hpp and runtime/profiles/pathofexile/poe_gamepad_find.hpp. Without arguments only made-up code is
// checked. Argument 1: the player's own copy of Path of Exile's or Path of Exile 2's program (read only, an arm64 or a
// universal file): the places are found in it, and again after its code was moved. "--print <file>" writes the hashes for the header.

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "core/controller_use.hpp"
#include "profiles/pathofexile/poe_gamepad_find.hpp"
#include "profiles/pathofexile/poe_gamepad_state.hpp"
#include "profiles/pathofexile/poe_menu_handover.hpp"
#include "profiles/pathofexile/poe_weather_find.hpp"

using namespace machlator;
namespace code = machlator::game::code;
namespace poe = machlator::profiles::pathofexile;

namespace {
int g_failed = 0, g_checks = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s\n", what);
}

template <typename T>
T get(const std::vector<uint8_t>& d, size_t at) {
    T v{};
    if (at + sizeof(T) <= d.size()) std::memcpy(&v, d.data() + at, sizeof(T));
    return v;
}

// The program as a file: sections by address, stored pointers as chained fixups.
struct File {
    struct Section {
        uint64_t addr, size, offset;
    };
    std::vector<uint8_t> bytes;
    size_t slice = 0;
    uint64_t base = 0;
    std::vector<Section> sections;
    std::vector<uint32_t> text;
    uint64_t text_at = 0;

    bool load(const char* path) {
        std::ifstream f(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        const auto be = [&](size_t at) { return __builtin_bswap32(get<uint32_t>(bytes, at)); };
        if (be(0) == 0xCAFEBABE) {
            for (uint32_t k = 0; k < be(4); ++k) {
                if (be(8 + 20 * k) == 0x0100000C) slice = be(8 + 20 * k + 8);
            }
            if (slice == 0) return false;
        }
        if (get<uint32_t>(bytes, slice) != 0xFEEDFACF) return false;
        size_t at = slice + 32;
        for (uint32_t c = 0; c < get<uint32_t>(bytes, slice + 16); ++c, at += get<uint32_t>(bytes, at + 4)) {
            if (get<uint32_t>(bytes, at) != 0x19) continue;
            const char* seg = reinterpret_cast<const char*>(bytes.data() + at + 8);
            if (std::strncmp(seg, "__TEXT", 16) == 0) base = get<uint64_t>(bytes, at + 24);
            for (uint32_t k = 0; k < get<uint32_t>(bytes, at + 64); ++k) {
                const size_t s = at + 72 + 80 * k;
                const uint32_t type = get<uint32_t>(bytes, s + 64) & 0xFF;
                if (type == 1 || type == 0x12) continue;
                const Section r{get<uint64_t>(bytes, s + 32), get<uint64_t>(bytes, s + 40), get<uint32_t>(bytes, s + 48)};
                sections.push_back(r);
                if (std::strncmp(seg, "__TEXT", 16) == 0 &&
                    std::strncmp(reinterpret_cast<const char*>(bytes.data() + s), "__text", 16) == 0) {
                    text_at = r.addr;
                    text.resize(r.size / 4);
                    std::memcpy(text.data(), bytes.data() + slice + r.offset, text.size() * 4);
                }
            }
        }
        return !text.empty();
    }
    const uint8_t* find(uint64_t addr, size_t n) const {
        for (const Section& s : sections) {
            if (addr >= s.addr && n <= s.size && addr - s.addr <= s.size - n) return bytes.data() + slice + s.offset + (addr - s.addr);
        }
        return nullptr;
    }
};

uint64_t file_pointer(void* ctx, uint64_t at) {
    const auto* f = static_cast<const File*>(ctx);
    const uint8_t* p = f->find(at, 8);
    if (!p) return 0;
    uint64_t v;
    std::memcpy(&v, p, 8);
    v &= 0xFFFFFFFFFull;  // DYLD_CHAINED_PTR_64(_OFFSET): the low 36 bits
    return v < f->base ? v + f->base : v;
}
std::u32string file_wide(void* ctx, uint64_t at, size_t n) {
    const auto* f = static_cast<const File*>(ctx);
    std::u32string out;
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* p = f->find(at + 4 * i, 4);
        char32_t c = 0;
        if (p) std::memcpy(&c, p, 4);
        if (c == 0) break;
        out.push_back(c);
    }
    return out;
}

poe::Program program(File& f) {
    poe::Program p;
    p.text_at = f.text_at;
    p.text = f.text.data();
    p.text_words = f.text.size();
    p.pointer = &file_pointer;
    p.wide = &file_wide;
    p.ctx = &f;
    return p;
}

void made_up_code() {
    // The parts that depend on the place do not count, everything else does.
    const uint32_t a[] = {0x90000008u, 0x913F8108u, 0xF9000008u, 0x94000010u, 0xF9402109u, 0x91004108u, 0xD65F03C0u};
    uint32_t b[7];
    std::memcpy(b, a, sizeof(a));
    b[0] = 0xB0000048u;                 // another page
    b[1] = 0x91008108u;                 // another place in it
    b[3] = 0x97FFFF10u;                 // another distance
    check(code::hash(a, 7) == code::hash(b, 7), "distances and page offsets do not count");
    b[4] = 0xF9402509u;                 // ldr x9, [x8, #0x48]: x8 holds the sum by now, this is a structure's offset
    check(code::hash(a, 7) != code::hash(b, 7), "a structure's offset counts");
    std::memcpy(b, a, sizeof(a));
    b[0] = 0x90000009u;
    check(code::hash(a, 7) != code::hash(b, 7), "a register counts");

    const uint32_t load_a[] = {0x90000008u, 0x39400100u, 0xF9400508u, 0xF9400908u};  // adrp x8; ldrb w0,[x8]; ldr x8,[x8,#8]; ldr x8,[x8,#16]
    uint32_t load_b[4];
    std::memcpy(load_b, load_a, sizeof(load_a));
    load_b[1] = 0x394F6100u;
    load_b[2] = 0xF9401D08u;
    check(code::hash(load_a, 4) == code::hash(load_b, 4), "loads from a page: the low bits do not count");
    load_b[3] = 0xF9400D08u;
    check(code::hash(load_a, 4) != code::hash(load_b, 4), "a load through the loaded pointer counts");

    std::vector<uint32_t> text(64, 0xD503201Fu);
    std::memcpy(&text[20], a, sizeof(a));
    const code::Piece pieces[1] = {{"a", 7, 4, 0xF9402109u, code::hash(a, 7)}};
    code::Found found[1];
    code::find(text.data(), text.size(), pieces, found);
    check(found[0].once() && found[0].at == 20, "a piece found");
    std::memcpy(&text[40], a, sizeof(a));
    code::find(text.data(), text.size(), pieces, found);
    check(found[0].matches == 2 && !found[0].once(), "a piece that is there twice is none");
    code::find(text.data(), 26, pieces, found);
    check(found[0].matches == 0, "a piece past the end is none");

    const uint32_t pair[] = {0xF0FFFFE8u, 0x913F8108u};  // adrp x8, -1 page; add x8, x8, #0xfe0
    check(code::page_address(pair, 0, 0x100005008ull) == 0x100004fe0ull, "an address behind");
    check(code::page_address(a, 1, 0x1000) == 0, "no ADRP, no address");
    check(code::branch_target(0x97FFFFFFu, 0x1000) == 0xFFC && code::branch_target(0x94000002u, 0x1000) == 0x1008,
          "branches both ways");

    poe::Program none;
    none.text = text.data();
    none.text_words = text.size();
    for (const poe::Build* b : {&poe::kPathOfExile, &poe::kPathOfExile2}) {
        check(!poe::find_places(none, *b).missing.empty(), "other programs have none of it");
    }
    check(!poe::find_menu(none).found(), "nor the menu");
}

// What the changed words do, for the four modes and the names' lengths (the instructions by their meaning).
void changed_words() {
    for (uint32_t mode = 0; mode < 4; ++mode) {
        const uint32_t w = (mode ^ mode >> 1) & 1;
        check(w == (mode == 1 || mode == 2 ? 1u : 0u), "mouse and keyboard, and the controller, can be chosen");
    }
    // Path of Exile 2: a number's bits.
    for (uint32_t mode = 0; mode < 5; ++mode) {
        check(((0x16u >> mode) & 1) == (mode == 1 || mode == 2 || mode == 4 ? 1u : 0u), "and the keys WASD in Path of Exile 2");
    }
    const poe::Change* c = poe::kPathOfExile2.changes;
    check(c[0].replacement == (0x52800000u | 0x16u << 5 | 8), "mov w8, #0x16");
    check(c[1].replacement == (0x1AC02400u | 19u << 16 | 8u << 5 | 19), "lsr w19, w8, w19");
    check(c[2].replacement == (0x12000000u | 19u << 5), "and w0, w19, #1");
    check(c[3].replacement == (0x54000001u | (79u - 57) << 5), "b.ne to the comparison with \"wasd\"");
    check(c[4].replacement == (0x35000000u | (79u - 65) << 5), "cbnz w0 to it");
    check(c[5].replacement == (0x52800000u | 2u << 5 | 19), "mov w19, #2");
    check(c[6].replacement == (0x14000000u | (97u - 67)), "b to the end that frees a long text");
    for (uint32_t letters : {18u, 7u}) check((letters == 7 ? 1u : 0u) + 1 == (letters == 7 ? 2u : 1u), "the mode of a name");
}

uint32_t bits(const poe::PadState& s) { return s.buttons[0] | s.buttons[1] << 8 | s.buttons[2] << 16; }

// The order the game asks for its buttons in (seen in its code: 0 + 7 for "cross up + right stick", 10 to go on, 11 back).
void pad_states() {
    using namespace machlator::frameworks;
    const auto one = [](uint32_t button) { return bits(poe::pad_state(1u << button, 0, 0, 0, 0, 0, 0)); };
    const uint32_t order[] = {kVgpDpadUp, kVgpDpadDown, kVgpDpadLeft, kVgpDpadRight, kVgpMenu, kVgpOptions, kVgpLeftThumbstickButton,
                              kVgpRightThumbstickButton, kVgpLeftShoulder, kVgpRightShoulder, kVgpA, kVgpB, kVgpX, kVgpY};
    for (uint32_t i = 0; i < 14; ++i) check(one(order[i]) == 1u << i, "a button at its place");
    check(one(kVgpHome) == 0, "the home button is the phone's");
    const poe::PadState s = poe::pad_state(1u << kVgpA | 1u << kVgpDpadLeft, -0.5f, 1, 0.25f, -1, 1, 0.05f);
    check(bits(s) == (1u << 10 | 1u << 2 | 1u << 14), "buttons together, a pulled trigger is one, a touched one is not");
    check(s.has && s.left_x == -0.5f && s.left_y == 1 && s.right_x == 0.25f && s.right_y == -1 && s.left_trigger == 1 &&
              s.right_trigger == 0.05f, "sticks and triggers as they are");
    check(bits(poe::pad_state(0, 0, 0, 0, 0, 0, 1)) == 1u << 15 && poe::pad_state(0, 0, 0, 0, 0, 0, 1).any_button(), "the right trigger");
    check(!poe::pad_state(0, 1, 1, 1, 1, 0, 0).any_button() && !poe::PadState{}.has, "a stick is no button, an empty state is none");
}

void controller_names() {
    for (const char* yes : {"_OBJC_CLASS_$_GCController", "_GCControllerDidConnectNotification", "GCController", "GCExtendedGamepad",
                            "_IOHIDManagerCreate", "IOHIDDeviceRegisterInputValueCallback", "_OBJC_CLASS_$_GCDualSenseGamepad"}) {
        check(machlator::is_controller_api(yes), yes);
    }
    for (const char* no : {"_OBJC_CLASS_$_GCKeyboard", "_GCMouseDidConnectNotification", "_OBJC_CLASS_$_NSEvent", "IOServiceMatching",
                           "SteamAPI_ISteamInput_GetConnectedControllers", "", "_", "_OBJC_CLASS_$_"}) {
        check(!machlator::is_controller_api(no), no);
    }
    check(machlator::names_controllers_for_itself("/a/Frameworks/Chromium Embedded Framework.framework/Chromium Embedded Framework") &&
              machlator::names_controllers_for_itself("libsteam_api.dylib") && !machlator::names_controllers_for_itself("/a/UnityPlayer.dylib"),
          "a browser and Steam name controllers for themselves");
    check(!machlator::game_reads_controllers(), "not asked yet");
    machlator::note_controller_api("_OBJC_CLASS_$_GCMouse");
    check(!machlator::game_reads_controllers(), "a mouse is no controller");
    machlator::note_controller_api("_IOHIDManagerCreate");
    check(machlator::game_reads_controllers(), "asked");
}

void menu_handover() {
    using Step = poe::MenuHandover::Step;
    poe::MenuHandover h;
    check(h.ask(false, true, 0) == Step::kStay && !h.presses_start(0), "the controller keeps its own menu");
    check(h.ask(true, false, 10) == Step::kLeave, "without the menu the pointer takes over at once");
    check(h.ask(true, true, 1000) == Step::kStay && h.presses_start(1000), "the menu is closed first");
    check(h.ask(true, true, 1130) == Step::kStay && !h.presses_start(1130), "the button is let go");
    check(h.ask(true, true, 1400) == Step::kStay && h.presses_start(1400), "and pressed again while the menu is there");
    check(h.ask(true, false, 1450) == Step::kStay, "a closed menu settles");
    check(!h.presses_start(1530), "nothing is pressed once it is closed");
    check(h.ask(true, false, 1700) == Step::kLeave && !h.presses_start(1700), "the pointer takes over");
    check(h.ask(true, true, 3000) == Step::kStay && h.ask(true, false, 3300) == Step::kLeave, "a second time the same way");
    check(h.ask(false, false, 3340) == Step::kStay, "a controller in use again keeps its place");
    check(h.ask(true, true, 5000) == Step::kStay && h.ask(true, true, 6300) == Step::kStay && !h.presses_start(6400),
          "a menu that stays is left alone, with the controller");
    check(h.ask(false, true, 6500) == Step::kStay && h.ask(true, false, 6600) == Step::kLeave, "the controller calls it off");

    poe::MenuHandover c;
    check(!c.click_waits(0, 0), "a click goes to a game that never asked");
    c.ask(false, false, 1000);
    check(c.click_waits(0, 1010), "a click waits while the game is on the controller");
    c.ask(true, false, 1040);
    check(c.click_waits(100, 1110) && !c.click_waits(130, 1140), "and goes on once the game stopped asking for it");
    c.ask(false, false, 2000);
    for (int64_t t = 2010; t < 3600; t += 40) c.ask(true, true, t);
    check(c.click_waits(1590, 3600) && !c.click_waits(1600, 3610), "it does not wait for ever");
    c.ask(true, true, 3620);
    check(!c.click_waits(0, 3630), "nor does the next one");
    c.ask(false, false, 3700);
    check(c.click_waits(0, 3710), "until the controller was used again");
}

int print(const char* path) {
    File f;
    if (!f.load(path)) return 2;
    for (const poe::Build* build : {&poe::kPathOfExile, &poe::kPathOfExile2}) for (const code::Piece& p : build->pieces) {
        // The piece is looked for by its anchor; every place of it is printed, the right one is known by its address.
        for (size_t i = p.anchor; i + p.words < f.text.size(); ++i) {
            if (f.text[i] != p.anchor_word) continue;
            const size_t first = i - p.anchor;
            std::printf("%s, %s 0x%llx 0x%016llxull\n", build->name, p.name, static_cast<unsigned long long>(f.text_at + 4 * first),
                        static_cast<unsigned long long>(code::hash(&f.text[first], p.words)));
        }
    }
    for (size_t i = poe::kOpenMenu2[0].anchor; i + poe::kOpenMenu2[0].words < f.text.size(); ++i) {
        if (f.text[i] != poe::kOpenMenu2[0].anchor_word) continue;
        const size_t first = i - poe::kOpenMenu2[0].anchor;
        std::printf("%s 0x%llx 0x%016llxull\n", poe::kOpenMenu2[0].name, static_cast<unsigned long long>(f.text_at + 4 * first),
                    static_cast<unsigned long long>(code::hash(&f.text[first], poe::kOpenMenu2[0].words)));
    }
    return 0;
}

// The keys of the weather: whole texts only, each once.
void weather_texts() {
    std::u32string t;
    const auto put = [&t](std::u32string_view s) {
        const size_t at = t.size();
        t += s;
        t += U'\0';
        return at;
    };
    const auto find = [&t](std::u32string_view s) { return poe::find_whole_text(reinterpret_cast<const uint32_t*>(t.data()), t.size(), s); };
    put(U"rotate_player_environment_ao");
    const size_t first = put(U"player_environment_ao"), second = put(U"player_environment_ao2");
    check(find(poe::kWeatherKeys[0]) == first && find(poe::kWeatherKeys[1]) == second, "a longer text is not the one looked for");
    check(find(poe::kWeatherKeys[2]) == poe::kNoText, "a text that is not there");
    const size_t third = put(poe::kWeatherKeys[2]);
    check(find(poe::kWeatherKeys[2]) == third, "the last text");
    put(poe::kWeatherKeys[2]);
    check(find(poe::kWeatherKeys[2]) == poe::kNoText, "a text that is there twice is none");
}

// Path of Exile 2's program holds each of them once.
void real_weather(const char* path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<uint32_t> w;
    in.seekg(0, std::ios::end);
    w.resize(static_cast<size_t>(in.tellg()) / 4);
    in.seekg(0);
    in.read(reinterpret_cast<char*>(w.data()), static_cast<std::streamsize>(w.size() * 4));
    std::printf("weather keys:");
    for (const std::u32string_view key : poe::kWeatherKeys) {
        const size_t at = poe::find_whole_text(w.data(), w.size(), key);
        check(at != poe::kNoText, "a weather key is in the program");
        std::printf(" 0x%llx", 0x100000000ull + 4ull * at);
    }
    std::printf("\n");
}

void real_program(const char* path) {
    File f;
    if (!f.load(path)) {
        check(false, "the program can be read");
        return;
    }
    const poe::Build* build = &poe::kPathOfExile;
    if (!poe::find_places(program(f), *build).missing.empty()) build = &poe::kPathOfExile2;
    check(build == &poe::kPathOfExile || !poe::find_places(program(f), poe::kPathOfExile).missing.empty(), "one of the two games");
    const poe::Places p = poe::find_places(program(f), *build);
    std::printf("%s: ", build->name);
    if (!p.missing.empty()) std::printf("not found: %s\n", p.missing.c_str());
    check(p.missing.empty(), "every place is in the program");
    if (!p.missing.empty()) return;
    if (build == &poe::kPathOfExile2) real_weather(path);
    const poe::MenuPlaces menu = poe::find_menu(program(f));
    std::printf("the menu: screens 0x%llx, active +0x%x, menu +0x%x\n", static_cast<unsigned long long>(menu.screens), menu.active, menu.escape_menu);
    check(menu.found() == (build == &poe::kPathOfExile2), "the menu of Path of Exile 2");
    std::printf("driver's table 0x%llx, allocator 0x%llx (tag 0x%x), changed words:", static_cast<unsigned long long>(p.driver_table),
                static_cast<unsigned long long>(p.allocate), p.allocate_tag);
    check(p.code_count == build->change_count, "every word to change");
    for (size_t i = 0; i < p.code_count; ++i) if (const poe::CodeWrite& w = p.code[i]; true) std::printf(" %llx", static_cast<unsigned long long>(w.at));
    std::printf("\n");
    check(p.allocate > f.text_at && p.allocate < f.text_at + 4 * f.text.size() && p.allocate % 4 == 0, "the allocator is code");
    check(p.allocate_tag != 0, "the allocator's tag");

    // Another build: everything from the middle of the code on lies 0x40000 further, its own distances kept.
    File moved = f;
    const size_t by = 0x10000;
    moved.text.insert(moved.text.begin(), by, 0xD503201Fu);
    moved.text_at = f.text_at - 4 * by;
    const poe::Places q = poe::find_places(program(moved), *build);
    check(q.missing.empty() && q.driver_table == p.driver_table && q.code[0].at == p.code[0].at, "the same places after a longer start");

    // One different word in a piece, one different name: nothing is changed.
    File other = f;
    other.text[(p.code[3].at - f.text_at) / 4 - 2] ^= 1u << 10;  // another place on the stack, another condition
    check(!poe::find_places(program(other), *build).missing.empty(), "another input mode function is refused");
    other = f;
    other.text[(p.code[0].at - f.text_at) / 4] = 0x52800020u;
    check(!poe::find_places(program(other), *build).missing.empty(), "an answer that is already another one is refused");
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--print") == 0) return print(argv[2]);
    made_up_code();
    weather_texts();
    changed_words();
    pad_states();
    controller_names();
    menu_handover();
    if (argc > 1) real_program(argv[1]);
    std::printf("%d checks, %d failed%s\n", g_checks, g_failed, argc > 1 ? "" : " (without the program itself)");
    return g_failed ? 1 : 0;
}
