#pragma once

// "Memory by owner" names the game's mappings, the malloc heap and the GPU's memory; everything else that is anonymous
// was one figure, "other anonymous": 720 MiB in Assassin's Creed Shadows, 578 MiB in Resident Evil Village on a phone
// with 8 GB (logs of 2026-12-24 / 22). This sorts that rest by the name the kernel shows for each mapping in
// /proc/self/smaps, so that a log says what it is: thread stacks, ART's heap, the graphics driver's heap, the copy of the
// game's program.
//
// No allocation and no lock: a fixed table, the largest names first when it is printed. Used by darwin_memory.cpp on its
// reporting thread; tests/test_metal_logic/memory_names_test.cpp runs it on a PC.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace machlator::darwin::memory_names {

constexpr int kMost = 48;      // different names kept; what comes after goes to "the rest"
constexpr int kNameBytes = 40;

struct Entry {
    char name[kNameBytes];
    uint64_t rss_kb = 0, swap_kb = 0;
    uint32_t mappings = 0;
};

struct Table {
    Entry entries[kMost];
    int count = 0;
    Entry rest{};  // names that found no place
};

// The kind of a mapping from its name in /proc/self/smaps ("" for an unnamed one): numbers that tell one thread, one
// arena or one address from the next are left out, so that all stacks are one row. `out` holds kNameBytes.
inline void kind_of(const char* name, char* out) {
    while (*name == ' ' || *name == '\t') ++name;
    size_t len = std::strlen(name);
    while (len && (name[len - 1] == '\n' || name[len - 1] == ' ')) --len;
    if (len == 0) {
        std::snprintf(out, kNameBytes, "unnamed");
        return;
    }
    // "[anon:stack_and_tls:12345]" -> "stack_and_tls", "[anon:dalvik-main space (region space)]" -> "dalvik-main space",
    // "[stack]" -> "stack", "[anon_shmem:x]" -> "x".
    const char* s = name;
    size_t n = len;
    if (s[0] == '[' && s[n - 1] == ']') {
        ++s;
        n -= 2;
        for (const char* prefix : {"anon:", "anon_shmem:"}) {
            const size_t pl = std::strlen(prefix);
            if (n > pl && std::strncmp(s, prefix, pl) == 0) {
                s += pl;
                n -= pl;
                break;
            }
        }
    }
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < static_cast<size_t>(kNameBytes); ++i) {
        const char c = s[i];
        if (c == '(' || c == ':' || c == '/') break;  // "(region space)", ":12345", a path after the kind
        if (c >= '0' && c <= '9') continue;           // which thread, which arena
        out[o++] = c;
    }
    while (o && (out[o - 1] == ' ' || out[o - 1] == '_' || out[o - 1] == '-' || out[o - 1] == '#')) --o;
    out[o] = 0;
    if (o == 0) std::snprintf(out, kNameBytes, "unnamed");
}

// The row for `name` (the mapping's whole name); a new one while there is room.
inline Entry* row(Table& t, const char* name) {
    char kind[kNameBytes];
    kind_of(name, kind);
    for (int i = 0; i < t.count; ++i) {
        if (std::strcmp(t.entries[i].name, kind) == 0) return &t.entries[i];
    }
    if (t.count == kMost) return &t.rest;
    Entry& e = t.entries[t.count++];
    std::memcpy(e.name, kind, kNameBytes);
    e.rss_kb = e.swap_kb = 0;
    e.mappings = 0;
    return &e;
}

// "stack_and_tls 96 + 12 in 131, dalvik-main space 64 + 0 in 2, ..." (MiB in memory + swapped, mappings), the largest
// first, up to `most` rows; what is left is summed at the end. Returns the bytes written.
inline size_t describe(const Table& t, int most, char* out, size_t out_size) {
    bool taken[kMost] = {};
    size_t used = 0;
    if (out_size) out[0] = 0;
    uint64_t left_rss = t.rest.rss_kb, left_swap = t.rest.swap_kb;
    uint32_t left_maps = t.rest.mappings;
    for (int row_n = 0; row_n < t.count; ++row_n) {
        int best = -1;
        for (int i = 0; i < t.count; ++i) {
            if (taken[i]) continue;
            if (best < 0 || t.entries[i].rss_kb + t.entries[i].swap_kb > t.entries[best].rss_kb + t.entries[best].swap_kb) best = i;
        }
        if (best < 0) break;
        taken[best] = true;
        const Entry& e = t.entries[best];
        if (row_n >= most || (e.rss_kb + e.swap_kb) < 1024 || used + 64 > out_size) {
            left_rss += e.rss_kb;
            left_swap += e.swap_kb;
            left_maps += e.mappings;
            continue;
        }
        used += static_cast<size_t>(std::snprintf(out + used, out_size - used, "%s%s %llu + %llu in %u", used ? ", " : "",
                                                  e.name, static_cast<unsigned long long>(e.rss_kb >> 10),
                                                  static_cast<unsigned long long>(e.swap_kb >> 10), e.mappings));
    }
    if ((left_rss || left_swap) && used + 48 <= out_size) {
        used += static_cast<size_t>(std::snprintf(out + used, out_size - used, "%sthe rest %llu + %llu in %u", used ? ", " : "",
                                                  static_cast<unsigned long long>(left_rss >> 10),
                                                  static_cast<unsigned long long>(left_swap >> 10), left_maps));
    }
    return used;
}

}  // namespace machlator::darwin::memory_names
