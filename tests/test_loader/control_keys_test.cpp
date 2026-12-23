// runtime/profiles/control/control_menu_keys.hpp. Without arguments a model of the game's loop and of its key manager is
// run: presses with a picture in every pass, in every other one and in irregular ones. Argument 1: the player's own copy of
// Control's program (read only, arm64): the places are found in it, and again after its code was moved.
// "--print <file>" writes the hashes for the header.

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "profiles/control/control_menu_keys.hpp"

namespace code = machlator::game::code;
namespace control = machlator::profiles::control;

namespace {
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
        uint8_t* e = bytes + control::kEventsAt;
        for (size_t k = 0; k < 2; ++k) {
            e[control::kKeys + k] = now[k] && !held[k];
            e[2 * control::kKeys + k] = !now[k] && held[k];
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
        const uint8_t* e = m.bytes + control::kEventsAt;
        seen.pressed += e[0];
        seen.down += e[control::kKeys];
        seen.up += e[2 * control::kKeys];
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
    m[control::kEventsAt + 1] = 1;
    kept.updated(m);
    m[control::kEventsAt + 1] = 0;
    m[control::kEventsAt + 3] = 1;
    kept.updated(m);
    check(kept.picture(m) && m[control::kEventsAt + 1] == 1 && kept.added(1) && !kept.added(3), "put back for the picture");
    check(!kept.picture(m) && m[control::kEventsAt + 1] == 0 && !kept.added(1), "and taken away when no turn follows");
    check(m[control::kEventsAt + 3] == 1, "the game's own event stays as the game left it");
    m[control::kEventsAt + 5] = 1;
    kept.updated(m);
    kept.forget();
    m[control::kEventsAt + 5] = 0;
    kept.updated(m);
    check(!kept.picture(m) && m[control::kEventsAt + 5] == 0, "a new key manager starts empty");
    check(m[control::kEventsAt - 1] == 0 && m[control::kEventsAt + control::kEventBytes] == 0 && !kept.added(9999), "nothing beside the lists");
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

    Program other = f;  // the lists at another place inside the key manager: another build
    bool changed = false;
    for (uint32_t& w : other.text) {
        if ((w & 0xFFFFFC00u) != (0x39400000u | 0x281u << 10)) continue;
        w += 1u << 10;
        changed = true;
    }
    check(changed && !control::find_places(other.text.data(), other.text.size(), other.text_at).missing.empty(),
          "a build with other lists is refused");
}
}  // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--print") == 0) return print(argv[2]);
    loop_model();
    lists_without_a_turn();
    const std::vector<uint32_t> nothing(4096, 0xD503201Fu);
    check(!control::find_places(nothing.data(), nothing.size(), 0x100000000ull).missing.empty(), "other programs have none of it");
    if (argc > 1) real_program(argv[1]);
    std::printf("%d checks, %d failed%s\n", g_checks, g_failed, argc > 1 ? "" : " (without the program itself)");
    return g_failed ? 1 : 0;
}
