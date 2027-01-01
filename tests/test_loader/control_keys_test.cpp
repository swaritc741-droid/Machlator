// runtime/profiles/control/control_menu_keys.hpp. Without arguments a model of the game's loop and of its key manager is
// run: presses with a picture in every pass, in every other one and in irregular ones. Argument 1: the player's own copy of
// Control's program (read only, arm64): the places are found in it, and again after its code was moved.
// "--print <file>" writes the hashes for the header.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "profiles/control/control_menu_keys.hpp"

namespace code = machlator::game::code;
namespace control = machlator::profiles::control;

namespace {
constexpr control::Lists kLists;

int g_failed = 0, g_checks = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s\n", what);
}

// The game's key manager as its code has it: a key that is held is pressed once, again after 0.2 s and then every 0.05 s;
// the lists are written anew at every turn; "down" and "up" are kept for the first two keys here.
struct Manager {
    uint8_t bytes[0x300] = {};
    float timer = 0;
    bool repeats = false, held[2] = {};

    void turn(const bool (&now)[2], float dt) {
        uint8_t* e = bytes + kLists.at;
        for (size_t k = 0; k < 2; ++k) {
            e[kLists.keys + k] = now[k] && !held[k];
            e[2 * kLists.keys + k] = !now[k] && held[k];
            e[k] = held[k] = now[k];
        }
        if (!now[0] && !now[1]) {
            timer = 0;
            repeats = false;
        } else if (timer > 0) {
            timer -= dt;
            e[0] = e[1] = 0;
        } else {
            timer = repeats ? 0.05f : 0.2f;
            repeats = true;
        }
    }
};

struct Seen {
    int pressed = 0, down = 0, up = 0;
};

// `picture(pass)`: whether this pass of the loop has one. Key 0 is pressed `presses` times for `hold` passes each, every
// `every` passes from pass `first` on.
template <typename Picture>
Seen play(bool fixed, int first, int presses, int hold, int every, Picture picture) {
    Manager m;
    control::KeptEvents kept;
    Seen seen;
    for (int pass = 0; pass < first + presses * every + 8; ++pass) {
        const int in = pass - first;
        const bool now[2] = {in >= 0 && in / every < presses && in % every < hold, false};
        m.turn(now, 1.0f / 60);
        if (fixed) kept.updated(m.bytes);
        if (!picture(pass)) continue;
        if (fixed) kept.picture(m.bytes);
        const uint8_t* e = m.bytes + kLists.at;
        seen.pressed += e[0];
        seen.down += e[kLists.keys];
        seen.up += e[2 * kLists.keys];
    }
    return seen;
}

void loop_model() {
    const auto all = [](int) { return true; };
    const auto even = [](int pass) { return pass % 2 == 0; };
    // The game alone: nothing is lost with a picture in every pass; with one in every other pass the half in which the
    // button went down decides, and presses at a steady rhythm are all lost.
    Seen s = play(false, 10, 20, 5, 20, all);
    check(s.pressed == 20 && s.down == 20 && s.up == 20, "a picture in every pass: the game takes every press");
    s = play(false, 11, 20, 5, 20, even);
    check(s.pressed == 0 && s.down == 0, "every other pass: presses between two pictures are all lost (the player's log)");
    for (int first : {10, 11}) {
        for (int hold = 1; hold < 9; ++hold) {
            s = play(true, first, 20, hold, 20, even);
            check(s.pressed == 20 && s.down == 20 && s.up == 20, "every other pass: each press arrives once");
        }
    }
    s = play(true, 10, 20, 5, 20, all);
    check(s.pressed == 20 && s.down == 20 && s.up == 20, "a picture in every pass: nothing is told twice");

    std::mt19937 dice(7);
    for (int round = 0; round < 200; ++round) {
        std::vector<char> has(2000);
        for (char& h : has) h = dice() % 100 < 40;
        s = play(true, static_cast<int>(dice() % 7), 40, 1 + static_cast<int>(dice() % 9), 40, [&](int pass) { return has[pass % 2000] || pass % 40 == 39; });
        check(s.pressed == 40 && s.down == 40 && s.up == 40, "irregular pictures: each press arrives once");
    }

    // Held: the repeats go on (0.2 s, then every 0.05 s), two of them never fall into one picture.
    const Seen every = play(false, 10, 1, 120, 130, all), half = play(true, 11, 1, 120, 130, even);
    check(every.pressed > 20 && half.pressed == every.pressed, "a held button repeats as often as with a picture in every pass");
}

void lists_without_a_turn() {
    // The menu closed right after a picture took an event that was put back: the lists stay as they are, the event does not.
    uint8_t m[0x300] = {};
    control::KeptEvents kept;
    m[kLists.at + 1] = 1;
    kept.updated(m);
    m[kLists.at + 1] = 0;
    m[kLists.at + 3] = 1;
    kept.updated(m);
    check(kept.picture(m) && m[kLists.at + 1] == 1 && kept.added(1) && !kept.added(3), "put back for the picture");
    check(!kept.picture(m) && m[kLists.at + 1] == 0 && !kept.added(1), "and taken away when no turn follows");
    check(m[kLists.at + 3] == 1, "the game's own event stays as the game left it");
    m[kLists.at + 5] = 1;
    kept.updated(m);
    kept.forget();
    m[kLists.at + 5] = 0;
    kept.updated(m);
    check(!kept.picture(m) && m[kLists.at + 5] == 0, "a new key manager starts empty");
    check(m[kLists.at - 1] == 0 && m[kLists.at + kLists.bytes()] == 0 && !kept.added(9999), "nothing beside the lists");
}

// Lists at another place and of another length, as another build may have them.
void other_lists() {
    const control::Lists lists{0x24C, 23};
    uint8_t m[0x300] = {};
    control::KeptEvents kept(lists);
    m[lists.at + lists.bytes() - 1] = 1;
    m[lists.at + lists.bytes()] = 1;
    kept.updated(m);
    m[lists.at + lists.bytes() - 1] = 0;
    m[lists.at + lists.bytes()] = 0;
    check(kept.picture(m) && m[lists.at + lists.bytes() - 1] == 1 && m[lists.at + lists.bytes()] == 0, "the last key of longer lists");
    kept.forget();
    check(kept.lists().at == lists.at && kept.lists().keys == lists.keys, "the lists stay where they are for a new key manager");

    // Only the first list is known.
    const control::Lists first{0x26C, 8, 1};
    uint8_t n[0x300] = {};
    control::KeptEvents one(first);
    n[first.at] = n[first.at + 7] = n[first.at + 8] = n[first.at - 1] = 1;
    one.updated(n);
    std::memset(n, 0, sizeof(n));
    check(one.picture(n) && n[first.at] == 1 && n[first.at + 7] == 1 && n[first.at + 8] == 0 && n[first.at - 1] == 0,
          "one list alone: its keys and nothing behind them");
}

// Made-up code with the shapes that find_places() looks for when the pieces are not as they were written down.
uint32_t bl(int64_t words) { return 0x94000000u | (static_cast<uint32_t>(words) & 0x3FFFFFFu); }
uint32_t cbz_w0(int64_t words) { return 0x34000000u | (static_cast<uint32_t>(words) & 0x7FFFFu) << 5; }
uint32_t tbnz_w0(int64_t words) { return 0x37000000u | (static_cast<uint32_t>(words) & 0x3FFFu) << 5; }
uint32_t strb(uint32_t t, uint32_t n, uint32_t at) { return 0x39000000u | at << 10 | n << 5 | t; }
uint32_t ldrb(uint32_t t, uint32_t n, uint32_t at) { return 0x39400000u | at << 10 | n << 5 | t; }
uint32_t add(uint32_t d, uint32_t n, uint32_t v) { return 0x91000000u | v << 10 | n << 5 | d; }
uint32_t mov(uint32_t d, uint32_t m) { return 0xAA0003E0u | m << 16 | d; }
uint32_t adrp(uint32_t d, int64_t pages) {
    const uint32_t v = static_cast<uint32_t>(pages) & 0x1FFFFFu;
    return 0x90000000u | (v & 3u) << 29 | (v >> 2) << 5 | d;
}

void places_by_meaning() {
    namespace d = control::detail;
    constexpr uint32_t kNop = 0xD503201Fu, kOne1 = 0x52800021u, kOne2 = 0x52800022u, kRet = 0xD65F03C0u;
    std::vector<uint32_t> t(6000, kNop);
    const auto calls = [&](size_t turn) { return d::picture_calls(t.data(), t.size(), turn); };
    // The loop calls at 100 (the turn) and at 260; the function at 2000 begins a picture with its call at 2020.
    t[100] = bl(3000);
    t[260] = bl(2000 - 260);
    t[2015] = bl(900);
    t[2016] = tbnz_w0(80);  // leaves to 2096
    t[2017] = kOne2;
    t[2018] = mov(0, 23);
    t[2019] = kOne1;
    t[2020] = bl(-1500);
    t[2021] = cbz_w0(75);
    check(calls(100) == std::set<size_t>{2020}, "the start of a picture is found");
    check(calls(300).empty(), "only behind the key manager's turn");
    t[2021] = cbz_w0(74);
    check(calls(100).empty(), "both ways out lead to one place");
    t[2021] = cbz_w0(75);
    t[2019] = kOne2;
    check(calls(100).empty(), "both arguments are set");
    t[2019] = kOne1;
    t[270] = bl(2000 - 270);
    check(calls(100).size() == 1, "called twice is one place");
    std::copy(t.begin() + 2015, t.begin() + 2022, t.begin() + 2115);
    check(calls(100).size() == 2, "two of them are not one");
    std::fill(t.begin() + 2115, t.begin() + 2122, kNop);
    t[280] = bl(-100000);  // out of the code
    check(calls(100).size() == 1, "a call out of the code");

    // The pointer to the key manager lies at 0x100200a80; a page takes 24 keys from lists at 0x28C.
    constexpr uint64_t kAt = 0x100000000ull, kPointer = 0x100200a80ull;
    const auto pages = [&](size_t i) { return static_cast<int64_t>(kPointer >> 12) - static_cast<int64_t>((kAt + 4 * i) >> 12); };
    const auto uses = [&](size_t i) { return d::uses_variable(t.data(), i, kAt + 4 * i, kPointer); };
    t[3000] = adrp(8, pages(3000));
    t[3001] = add(8, 8, 0xa80);
    check(uses(3000), "the address of the pointer");
    t[3001] = 0xF9400000u | (0xa80 / 8) << 10 | 8u << 5 | 21u;
    check(uses(3000), "its value read at once");
    t[3001] = 0xF9400000u | (0xa88 / 8) << 10 | 8u << 5 | 21u;
    check(!uses(3000), "the variable after it");
    t[3001] = add(9, 9, 0xa80);
    check(!uses(3000), "another register");
    t[3001] = add(8, 8, 0xa80);
    t[3006] = ldrb(9, 9, 0x40);
    t[3010] = ldrb(9, 9, 0x28C);
    t[3018] = ldrb(9, 9, 0x28C + 24);
    t[3027] = ldrb(8, 8, 0x28C + 48);
    control::Lists lists;
    check(d::lists_read(t.data(), t.size(), 3000, lists) && lists.at == 0x28C && lists.keys == 24, "the lists as a page reads them");
    t[3027] = ldrb(8, 8, 0x28C + 47);
    check(!d::lists_read(t.data(), t.size(), 3000, lists), "uneven distances are no lists");
    t[3027] = ldrb(8, 8, 0x28C + 48);
    t[3030] = ldrb(8, 8, 0x28C + 72);
    check(!d::lists_read(t.data(), t.size(), 3000, lists), "nor are four loads");
    t[3030] = kNop;

    // The key manager's turn at 4000 with x20 as itself.
    lists = {0x28C, 24};
    const auto stored = [&](const control::Lists& l) { return d::lists_stored(t.data(), t.size(), 4000, l); };
    t[4003] = mov(20, 0);
    for (uint32_t key = 0; key < 24; ++key) t[4100 + 3 * key] = strb(0, 20, 0x28C + 72 + key);
    for (uint32_t key = 15; key < 19; ++key) {
        t[4020 + 2 * key] = strb(0, 20, 0x28C + 24 + key);
        t[4021 + 2 * key] = strb(8, 20, 0x28C + 48 + key);
    }
    check(!stored(lists), "the held keys have to become the pressed ones");
    t[4200] = add(8, 20, 0x28C);
    check(stored(lists), "the turn stores the same lists");
    check(!stored({0x26C, 24}) && !stored({0x28C, 21}) && !stored({0x28C, 25}), "and no others");
    t[4100] = strb(0, 21, 0x28C + 72);
    check(!stored(lists), "a key that is stored elsewhere");
    t[4100] = strb(0, 20, 0x28C + 72);
    control::Lists found;
    check(d::lists_of_turn(t.data(), t.size(), 4000, found) && found.at == 0x28C && found.keys == 24 && found.count == 3,
          "the lists from the turn alone");
    t[4460] = kRet;

    // A page that asks for one key after another: "compare with 1" as one compiler writes it, "is it zero" as another.
    constexpr uint32_t kKeysAsked[6] = {6, 7, 5, 4, 0, 1};
    const auto asks = [&](size_t at, bool compare) {
        t[at] = adrp(20, pages(at));
        t[at + 1] = add(20, 20, 0xa80);
        for (uint32_t k = 0; k < 6; ++k) {
            t[at + 3 + 3 * k] = ldrb(9, 8, 0x28C + kKeysAsked[k]);
            t[at + 4 + 3 * k] = compare ? 0x7100053Fu : 0x340000E9u;  // cmp w9, #1 : cbz w9
            t[at + 5 + 3 * k] = compare ? 0x540002E0u : kNop;         // b.eq
        }
    };
    for (const bool compare : {true, false}) {
        asks(5000, compare);
        check(d::pressed_read(t.data(), t.size(), 5000, found) && found.at == 0x28C && found.keys == 8 && found.count == 1,
              "the first list as a page asks for its keys");
    }
    t[5010] = kNop;
    check(!d::pressed_read(t.data(), t.size(), 5000, found), "a byte that is not asked about is something else");
    asks(5000, true);
    for (size_t i = 5000; i < 5024; ++i) t[i] = kNop;

    const std::vector<std::string> lines = control::looks_like_them(t.data(), t.size(), kAt, kPointer);
    check(lines.size() == 4 && lines[0].rfind("pointer 100002ee0: ", 0) == 0, "the code of a page goes to the log");
    t[2017] = kOne1;
    t[2018] = mov(0, 23);
    t[2018] = kOne1;
    t[2019] = kOne2;
    check(control::looks_like_them(t.data(), t.size(), kAt, 0).size() == 1, "and of a call that looks like the start of a picture");
    for (size_t i = 0; i + 60 < t.size(); i += 60) t[i] = kOne1, t[i + 1] = kOne2, t[i + 2] = bl(1);
    check(control::looks_like_them(t.data(), t.size(), kAt, kPointer).size() == 24, "but not without end");
    check(control::looks_like_them(t.data(), t.size(), kAt, kPointer, 4000).size() == 24 + 40, "the turn comes with it whole");
    check(control::looks_like_them(t.data(), t.size(), kAt, kPointer, t.size() - 13).size() == 24 + 2, "and ends with the code");
    for (size_t end = 1; end < 60; ++end) {  // nothing is read behind the code (seen by the sanitizer)
        const std::vector<uint32_t> cut(t.begin() + 1990, t.begin() + 1990 + static_cast<std::ptrdiff_t>(end));
        control::looks_like_them(cut.data(), cut.size(), kAt, kPointer);
        d::picture_calls(cut.data(), cut.size(), 0);
        d::lists_stored(cut.data(), cut.size(), 0, lists);
        d::pressed_read(cut.data(), cut.size(), 0, found);
        d::lists_of_turn(cut.data(), cut.size(), 0, found);
    }
}

struct Program {
    std::vector<uint32_t> text;
    uint64_t text_at = 0;

    bool load(const char* path) {
        std::ifstream f(path, std::ios::binary);
        const std::vector<char> d{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
        const auto u32 = [&](size_t at) { uint32_t v = 0; if (at + 4 <= d.size()) std::memcpy(&v, &d[at], 4); return v; };
        const auto u64 = [&](size_t at) { uint64_t v = 0; if (at + 8 <= d.size()) std::memcpy(&v, &d[at], 8); return v; };
        if (u32(0) != 0xFEEDFACF) return false;
        size_t at = 32;
        for (uint32_t c = 0; c < u32(16) && u32(at + 4) != 0; ++c, at += u32(at + 4)) {
            if (u32(at) != 0x19) continue;
            for (uint32_t k = 0; k < u32(at + 64); ++k) {
                const size_t s = at + 72 + 80 * k;
                if (std::strncmp(&d[s], "__text", 16) != 0 || std::strncmp(&d[s + 16], "__TEXT", 16) != 0) continue;
                text_at = u64(s + 32);
                text.resize(u64(s + 40) / 4);
                std::memcpy(text.data(), &d[u32(s + 48)], text.size() * 4);
            }
        }
        return !text.empty();
    }
};

int print(const char* path) {
    Program f;
    if (!f.load(path)) return 2;
    for (const code::Piece& p : control::detail::kPieces) {
        for (size_t i = p.anchor; i - p.anchor + p.words <= f.text.size(); ++i) {
            if (f.text[i] != p.anchor_word) continue;
            const size_t first = i - p.anchor;
            std::printf("%s 0x%llx 0x%016llxull\n", p.name, static_cast<unsigned long long>(f.text_at + 4 * first),
                        static_cast<unsigned long long>(code::hash(&f.text[first], p.words)));
        }
    }
    return 0;
}

void real_program(const char* path) {
    Program f;
    if (!f.load(path)) {
        check(false, "the program can be read");
        return;
    }
    const control::Places p = control::find_places(f.text.data(), f.text.size(), f.text_at);
    if (!p.missing.empty()) std::printf("not found: %s\n", p.missing.c_str());
    check(p.missing.empty(), "every place is in the program");
    if (!p.missing.empty()) return;
    std::printf("key manager's turn 0x%llx called at 0x%llx, start of a picture 0x%llx called at 0x%llx, the manager's pointer 0x%llx\n",
                static_cast<unsigned long long>(p.update), static_cast<unsigned long long>(p.update_call),
                static_cast<unsigned long long>(p.picture), static_cast<unsigned long long>(p.picture_call),
                static_cast<unsigned long long>(p.manager));

    Program moved = f;  // another build: everything lies further on, its own distances kept
    const size_t by = 0x10000;
    moved.text.insert(moved.text.begin(), by, 0xD503201Fu);
    moved.text_at = f.text_at - 4 * by;
    const control::Places q = control::find_places(moved.text.data(), moved.text.size(), moved.text_at);
    check(q.missing.empty() && q.update == p.update && q.picture_call == p.picture_call && q.manager == p.manager,
          "the same places after a longer start");

    Program other = f;  // a page that takes its events from elsewhere than the key manager puts them
    bool changed = false;
    for (uint32_t& w : other.text) {
        if ((w & 0xFFFFFC00u) != (0x39400000u | 0x281u << 10)) continue;
        w += 1u << 10;
        changed = true;
    }
    check(changed && !control::find_places(other.text.data(), other.text.size(), other.text_at).missing.empty(),
          "a build whose code does not agree about the lists is refused");

    // Another build: the table of names two entries longer, so the lists lie further on; the picture's function longer.
    const auto word = [&](uint64_t at) -> size_t { return static_cast<size_t>((at - f.text_at) / 4); };
    Program longer = f;
    const auto moves = [](uint32_t w) { return (w & 0xFF800000u) == 0x39000000u && (w >> 10 & 0xFFFu) >= 0x258 && (w >> 10 & 0xFFFu) < 0x2C4; };
    size_t moved_words = 0;
    const auto shift = [&](size_t from, size_t count) {
        for (size_t i = from; i < from + count && i < longer.text.size(); ++i) {
            uint32_t& w = longer.text[i];
            const bool sum = w >> 22 == 0x91000000u >> 22 && (w >> 10 & 0xFFFu) == 0x26C;
            if (moves(w) || sum) w += 0x40u << 10, ++moved_words;
        }
    };
    shift(word(p.update), 480);
    for (size_t i = 0; i + 45 < longer.text.size(); ++i) {
        if (code::hash(&f.text[i], 45) == control::detail::kPieces[control::detail::kReader].hash) {
            shift(i, 45);
            longer.text[i + 11] += 0x40u << 10;  // the length of the table
        }
    }
    longer.text[word(p.picture_call) - 4] += 6u << 5;
    longer.text[word(p.picture_call) + 1] += 6u << 5;
    const control::Places r = control::find_places(longer.text.data(), longer.text.size(), longer.text_at);
    if (!r.missing.empty()) std::printf("another build: not found: %s\n", r.missing.c_str());
    check(moved_words > 40 && r.missing.empty() && r.by_meaning && r.lists.at == kLists.at + 0x40 && r.lists.keys == kLists.keys &&
          r.update == p.update && r.picture_call == p.picture_call && r.picture == p.picture && r.manager == p.manager,
          "another build is found by what its code does");
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--print") == 0) return print(argv[2]);
    loop_model();
    lists_without_a_turn();
    other_lists();
    places_by_meaning();
    const std::vector<uint32_t> nothing(4096, 0xD503201Fu);
    check(!control::find_places(nothing.data(), nothing.size(), 0x100000000ull).missing.empty(), "other programs have none of it");
    if (argc > 1) real_program(argv[1]);
    std::printf("%d checks, %d failed%s\n", g_checks, g_failed, argc > 1 ? "" : " (without the program itself)");
    return g_failed ? 1 : 0;
}
