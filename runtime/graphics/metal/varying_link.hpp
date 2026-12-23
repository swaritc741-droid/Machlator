#pragma once

// Which vertex output feeds which fragment input. Metal pairs them by name ([[user(name)]]), Vulkan by Location, and each
// function is translated on its own: a name the translator has a Location for (air_lower.hpp varying_location) meets itself,
// any other takes a free one, which may be another in each stage. So a varying that is not at the Location its name alone
// gives carries its name in the SPIR-V (OpName), and the pipeline, which knows both functions, moves the vertex function's
// outputs to where the fragment function reads them.
//
// Path of Exile 2 (0.5.48, logs of 2026-12-21): color3 and generated names (auto_...), up to Location 30 in one stage and 25
// in the other. Wrong pairs are a wrong picture; a Location above 27 is more than Qualcomm's driver has
// (maxFragmentInputComponents = 112), and its compiler ends the process on an assertion (begin + size < MAX_VPC_LIMIT).
//
// No Vulkan here: the same code runs in the PC tests.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

namespace machlator::gfx::metal {

// The last Location a varying gets while there is room: 28 of them, 112 components.
constexpr uint32_t kVaryingMaxLocation = 27;
// What a stage with more than 28 varyings goes on with; 31 is the emulated clip distances' (kClipEmulLocation).
constexpr uint32_t kVaryingLastLocation = 30;

// What a varying is known by in both stages. A name with a Location of its own: that Location + 1, whatever the name's
// spelling (texcoord10_centroid0 is texcoord10). Any other: a hash of the name with the top bit set.
inline uint32_t varying_tag_of_location(uint32_t loc) { return loc + 1; }
inline uint32_t varying_tag_of_name(const std::string& name) {
    uint32_t h = 2166136261u;  // FNV-1a
    for (const unsigned char c : name) h = (h ^ c) * 16777619u;
    return h | 0x80000000u;
}

// The OpName of a varying that is not at its name's own Location: "mlrv<tag, 8 hex digits>.<name>".
inline std::string varying_debug_name(uint32_t tag, const std::string& name) {
    char head[16];
    std::snprintf(head, sizeof(head), "mlrv%08x.", tag);
    return head + name;
}
// The tag in the words of an OpName's string; 0 = another name.
inline uint32_t varying_tag_in_name(const uint32_t* str, size_t words) {
    if (words < 3 || str[0] != 0x76726C6Du /* "mlrv" */) return 0;
    char hex[9] = {};
    std::memcpy(hex, str + 1, 8);
    uint32_t tag = 0;
    for (int i = 0; i < 8; ++i) {
        const char c = hex[i];
        const uint32_t d = c >= '0' && c <= '9' ? static_cast<uint32_t>(c - '0') : c >= 'a' && c <= 'f' ? static_cast<uint32_t>(c - 'a' + 10) : 16u;
        if (d > 15) return 0;
        tag = tag << 4 | d;
    }
    return tag;
}

// Where the outputs of a vertex function go for one fragment function.
struct VaryingLink {
    uint8_t to[32] = {};   // by the Location the function was translated with
    uint32_t outputs = 0;  // Locations it was translated with
    uint32_t written = 0;  // Locations it writes once moved
    bool moved = false;    // false: the two fit as they are

    // For the names of pipeline parts.
    std::string key() const {
        std::string k;
        char b[8];
        for (uint32_t v = 0; v < 32; ++v) {
            if (!(outputs >> v & 1u) || to[v] == v) continue;
            std::snprintf(b, sizeof(b), "%x>%x,", v, to[v]);
            k += b;
        }
        return k;
    }
};

// Tags by Location; 0 = the Location's own (varying_tag_of_location).
inline VaryingLink link_varyings(uint32_t out_mask, const uint32_t (&out_tags)[32], uint32_t in_mask, const uint32_t (&in_tags)[32]) {
    VaryingLink l;
    l.outputs = out_mask;
    const auto tag = [](const uint32_t(&tags)[32], uint32_t loc) { return tags[loc] ? tags[loc] : varying_tag_of_location(loc); };
    uint32_t left = 0;
    for (uint32_t v = 0; v < 32; ++v) {
        if (!(out_mask >> v & 1u)) continue;
        uint32_t f = 0;
        while (f < 32 && !((in_mask & ~l.written) >> f & 1u && tag(in_tags, f) == tag(out_tags, v))) ++f;
        if (f == 32) {
            left |= 1u << v;
            continue;
        }
        l.to[v] = static_cast<uint8_t>(f);
        l.written |= 1u << f;
    }
    // Outputs this fragment function does not read stay where they are if they can. One that stays at an input of another name
    // feeds it what it always did: such an input has no output at all in Metal, and Vulkan wants one.
    for (uint32_t v = 0; v < 32; ++v) {
        if (!(left >> v & 1u) || (l.written >> v & 1u)) continue;
        l.to[v] = static_cast<uint8_t>(v);
        l.written |= 1u << v;
        left &= ~(1u << v);
    }
    // The rest go to what is free: where nothing is read first.
    for (uint32_t v = 0; v < 32; ++v) {
        if (!(left >> v & 1u)) continue;
        const uint32_t usual = (2u << kVaryingMaxLocation) - 1, any = (2u << kVaryingLastLocation) - 1;
        uint32_t room = usual & ~l.written & ~in_mask;
        if (!room) room = usual & ~l.written;
        if (!room) room = any & ~l.written;
        if (!room) room = ~l.written;  // never none: a stage has at most 32
        const uint32_t f = static_cast<uint32_t>(__builtin_ctz(room));
        l.to[v] = static_cast<uint8_t>(f);
        l.written |= 1u << f;
    }
    for (uint32_t v = 0; v < 32; ++v) l.moved |= (out_mask >> v & 1u) && l.to[v] != v;
    return l;
}

// Writes the Locations of `link` into a vertex (or tessellation evaluation) module. The number of outputs it moved.
inline uint32_t move_varying_outputs(std::vector<uint32_t>& spv, const VaryingLink& link) {
    std::unordered_set<uint32_t> outputs;
    const auto each = [&](auto&& f) {
        for (size_t i = 5; i < spv.size();) {
            const uint32_t op = spv[i] & 0xFFFF, wc = spv[i] >> 16;
            if (wc == 0 || i + wc > spv.size() || op == 54 /* OpFunction: the globals end */) break;
            f(op, wc, &spv[i + 1]);
            i += wc;
        }
    };
    each([&](uint32_t op, uint32_t wc, const uint32_t* a) {
        if (op == 59 /* OpVariable */ && wc >= 4 && a[2] == 3 /* Output */) outputs.insert(a[1]);
    });
    uint32_t n = 0;
    each([&](uint32_t op, uint32_t wc, uint32_t* a) {
        if (op != 71 /* OpDecorate */ || wc < 4 || a[1] != 30 /* Location */ || a[2] >= 32 || !outputs.count(a[0])) return;
        if (!(link.outputs >> a[2] & 1u) || link.to[a[2]] == a[2]) return;
        a[2] = link.to[a[2]];
        ++n;
    });
    return n;
}

}  // namespace machlator::gfx::metal
