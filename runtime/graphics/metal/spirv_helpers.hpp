// Helper pixels kept alive until after the last texture read of a pixel shader (Turnip on Adreno 8xx).
//
// ir3 ends helper pixels ((eq)) after the last instruction that needs them, and a read with an explicit LOD or a fetch
// does not count: the last bindless reads of a shader then run without helpers and the GPU faults there (Resident Evil
// Village, 2026-12-21; metal_shaders.hpp set_helper_texel_reads). A quad operation counts, so one has to come after every
// read and depend on it, or the compiler moves the read behind it.
//
// Every read adds one component to a word of the shader's own (bitwise or), and in the last block the word goes through one
// quad swap whose result, a zero, is worked into every output written there and into the shader's own discard: the driver
// drops outputs that have no attachment, and what fed them alone goes with them. A shader without such an end, or one that
// writes memory, has a swap behind every read, worked into all components of what it read.
//
// Up to 0.5.93 two swaps, there and back, stood behind the first component of every read. That was dear (Mesa 26.2.4 as
// Adreno 830, 231 shaders of six games: 2.6 times the cat5 instructions of the plain shader, its estimated waits for them
// +84 %). Inside a branch its result was undefined: a neighbour that is not in the branch does not run the first swap, and
// the second one fetches that swap's result from it. And it did nothing for a read whose red nobody uses.
//
// The price of one swap for all: a read the driver would have dropped, since its result reaches nothing in this pipeline (an
// output without an attachment, a varying that is a constant), stays. 232 shaders of six games as Adreno 830: 44 such reads
// beside 2036, and reads and swaps together 5884 before, 2426 now.
//
// Hence the zero: of n and n + 1 one is even, so (n & (n + 1)) & 1 is 0 for whatever n the swap gives, and no value
// changes by it.
//
// A trial (`end_through_writes`, metal_shaders.hpp kTranslatorAbEndSwapWrites, off by default): a shader that writes an image
// keeps the one swap at its end when it has three reads or more, and each write gets a swap of the word as it is there,
// worked into the texel it writes. Every read before a write reaches that write through its swap, every read behind it
// reaches the end's; so each read is still followed by a quad operation that depends on it and that the compiler has to
// keep. Assassin's Creed Shadows' terrain functions have up to 94 reads and one write; with the trial the game's fragment
// functions have 4.4 % fewer instructions and a quarter fewer of the texture kind (offline Turnip as Adreno 830,
// 2026-12-25; 12 of 106 change). With a read or two the swap behind each read ends the helper pixels sooner, so those keep
// it. No phone has said yet that the fault stays away with it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <unordered_map>
#include <vector>

namespace machlator::gfx::metal {

struct KeptReads {
    uint32_t reads = 0;   // texture reads found
    bool at_end = false;  // one swap in the last block; else one behind each read
};

// For a fragment shader. A module without reads, or one that does not parse, is left alone. `behind_each`: a swap behind every
// read whatever the shader is like (metal_shaders.hpp OtherShaderForm: no word that lives through the whole shader).
// `end_through_writes`: the trial above.
inline KeptReads keep_helpers_through_reads(std::vector<uint32_t>& words, bool behind_each = false, bool end_through_writes = false) {
    constexpr uint32_t kOutput = 3, kPrivate = 6;
    constexpr uint32_t kFewReads = 3;  // below it a shader that writes an image keeps a swap behind each read
    KeptReads result;
    if (words.size() < 5 || words[0] != 0x07230203u) return result;
    struct Type {
        uint32_t op, a, b;  // int: width, signedness; float: width; vector: component, count; pointer: class, pointee
    };
    std::unordered_map<uint32_t, Type> types;
    std::unordered_map<uint32_t, uint32_t> outputs;   // variable -> type of its value
    std::unordered_map<uint32_t, uint32_t> read_use;  // vector -> the lowest component something takes from it
    std::unordered_map<uint32_t, uint32_t> uvec;      // component count -> vector of u32
    const auto scalar_of = [&](uint32_t t) {
        const auto it = types.find(t);
        return it != types.end() && it->second.op == 23 ? it->second.a : t;
    };
    const auto is_32bit = [&](uint32_t t) {
        const auto it = types.find(t);
        return it != types.end() && (it->second.op == 21 || it->second.op == 22) && it->second.a == 32;
    };
    const auto is_read = [&](uint32_t op, uint32_t n, const uint32_t* w) {
        return op >= 87 && op <= 98 && n >= 3 && is_32bit(scalar_of(w[1]));  // OpImageSample* ... OpImageRead
    };
    const auto used = [&](uint32_t vec, uint32_t comp) {
        const auto [it, added] = read_use.emplace(vec, comp);
        if (!added && comp < it->second) it->second = comp;
    };
    // end_through_writes: the types of what the functions compute and of the constants, to know what a write writes.
    std::unordered_map<uint32_t, uint32_t> value_type;
    std::vector<uint8_t> is_type(end_through_writes ? size_t{words[3]} + 1 : 0, 0);
    const auto texel_type = [&](uint32_t texel) -> uint32_t {  // 0: not something a zero can be worked into
        const auto it = value_type.find(texel);
        return it != value_type.end() && is_32bit(scalar_of(it->second)) ? it->second : 0;
    };
    uint32_t image_writes = 0;
    uint32_t main_fn = 0, u32 = 0, void_t = 0, bool_t = 0, ways_out = 0;
    uint32_t fn = 0, fn_result = 0, fn_params = 0, fn_param_type = 0, demote_fn = 0;
    size_t first_fn = 0, store = 0, end = 0;  // end: where the last block's swap goes
    bool in_function = false, no_end = false, has_group = false, has_quad = false, sinks = false;
    for (size_t i = 5; i < words.size();) {
        const uint32_t n = words[i] >> 16, op = words[i] & 0xffffu;
        if (n == 0 || n > words.size() - i) return {};
        const uint32_t* w = &words[i];
        if (end_through_writes && n >= 2 && w[1] < is_type.size()) {
            if (op >= 19 && op <= 39) {  // OpTypeVoid ... OpTypeForwardPointer
                is_type[w[1]] = 1;
            } else if (n >= 3 && is_type[w[1]] && (in_function || (op >= 41 && op <= 52) || op == 1)) {  // constants, OpUndef
                value_type[w[2]] = w[1];
            }
        }
        if (op == 17 && n == 2) {
            has_group |= w[1] == 61;
            has_quad |= w[1] == 68;
        } else if (op == 15 && n >= 3) {
            main_fn = w[2];
        } else if (op == 19 && n == 2) {
            void_t = w[1];
        } else if (op == 20 && n == 2) {
            bool_t = w[1];
        } else if ((op >= 21 && op <= 23 && n >= 3) || (op == 32 && n == 4)) {
            types[w[1]] = {op, w[2], n > 3 ? w[3] : 0};
            if (op == 21 && w[2] == 32 && n > 3 && w[3] == 0) u32 = w[1];
            if (op == 23 && n > 3 && u32 != 0 && w[2] == u32) uvec[w[3]] = w[1];
        } else if (op == 59 && n >= 4 && w[3] == kOutput) {
            const auto ptr = types.find(w[1]);
            if (ptr != types.end() && is_32bit(scalar_of(ptr->second.b))) outputs[w[2]] = ptr->second.b;
        } else if (op == 54 && n == 5) {
            if (!in_function) first_fn = i;
            in_function = true;
            fn = w[2];
            fn_result = w[1];
            fn_params = 0;
        } else if (op == 55 && n == 3) {
            ++fn_params;
            fn_param_type = w[1];
        } else if (op == 5380 && fn_params == 1 && fn_param_type == bool_t && fn_result == void_t) {
            demote_fn = fn;  // OpDemoteToHelperInvocation in the translator's demote(bool)
        } else if (op == 248 || op == 57) {  // a new block; OpFunctionCall: may read
            store = 0;
        } else if (op == 62 && n >= 3) {
            if (fn == main_fn && store == 0 && outputs.count(w[1]) != 0) store = i;
            if (n > 3 && (w[3] & 2u) != 0) no_end = true;  // Aligned: a write through an address
        } else if (op == 253 && fn == main_fn) {
            ++ways_out;
            end = store != 0 ? store : i;
            sinks = store != 0;
        } else if (op == 99 && end_through_writes && n >= 4 && texel_type(w[3]) != 0) {
            ++image_writes;  // OpImageWrite: a swap of its own where the one at the end is taken
        } else if (op == 252 || op == 4416 || op == 99 || (op >= 227 && op <= 242)) {
            no_end = true;  // OpKill, OpTerminateInvocation, OpImageWrite, atomics
        } else if (op == 81 && n == 5) {
            used(w[3], w[4]);
        } else if (op == 79 && n > 5) {
            for (uint32_t k = 5; k < n; ++k) {
                if (w[k] < 4) used(w[3], w[k]);
            }
        } else if (is_read(op, n, w)) {
            ++result.reads;
            store = 0;
        }
        i += n;
    }
    if (result.reads == 0 || first_fn == 0 || main_fn == 0) return {};
    if (image_writes != 0 && result.reads < kFewReads) no_end = true;
    result.at_end = !behind_each && ways_out == 1 && !no_end && (sinks || demote_fn != 0);

    uint32_t next = words[3];
    std::vector<uint32_t> out;
    out.reserve(words.size() + 96 + result.reads * 40);
    const auto put = [&](uint32_t op, std::initializer_list<uint32_t> operands) {
        out.push_back(static_cast<uint32_t>((operands.size() + 1) << 16) | op);
        out.insert(out.end(), operands.begin(), operands.end());
    };
    const bool new_u32 = u32 == 0;
    if (new_u32) u32 = next++;
    const uint32_t zero = next++, one = next++, subgroup = next++;
    const uint32_t ptr = next++, word = next++;  // at_end only
    const auto component_bits = [&](uint32_t value, uint32_t type, uint32_t k) {  // component k as a u32
        const uint32_t comp = scalar_of(type);
        uint32_t c = value;
        if (comp != type) {
            c = next++;
            put(81 /* OpCompositeExtract */, {comp, c, value, k});
        }
        if (comp == u32) return c;
        const uint32_t bits = next++;
        put(124 /* OpBitcast */, {u32, bits, c});
        return bits;
    };
    const auto swapped_zero = [&](uint32_t v) {  // 0, by way of a quad swap of v that the compiler has to make
        const uint32_t s = next++, s1 = next++, a = next++, z = next++;
        put(366 /* OpGroupNonUniformQuadSwap */, {u32, s, subgroup, v, zero /* horizontal */});
        put(128 /* OpIAdd */, {u32, s1, s, one});
        put(199 /* OpBitwiseAnd */, {u32, a, s, s1});
        put(199 /* OpBitwiseAnd */, {u32, z, a, one});
        return z;
    };
    // `id` = `value` with the zero z worked into its first component, or into all of them
    const auto with_zero = [&](uint32_t type, uint32_t id, uint32_t value, uint32_t z, bool all) {
        const uint32_t comp = scalar_of(type);
        if (comp != type && !all) {
            const uint32_t bits = component_bits(value, type, 0), r = next++;
            put(198 /* OpBitwiseXor */, {u32, r, bits, z});
            uint32_t back = r;
            if (comp != u32) {
                back = next++;
                put(124 /* OpBitcast */, {comp, back, r});
            }
            put(82 /* OpCompositeInsert */, {type, id, back, value, 0u});
            return;
        }
        uint32_t bits_t = u32, zeros = z;
        if (comp != type) {
            const uint32_t count = types[type].b;
            bits_t = uvec[count];
            zeros = next++;
            out.push_back(((count + 3) << 16) | 80 /* OpCompositeConstruct */);
            out.insert(out.end(), {bits_t, zeros});
            out.insert(out.end(), count, z);
        }
        uint32_t bits = value;
        if (type != bits_t) {
            bits = next++;
            put(124 /* OpBitcast */, {bits_t, bits, value});
        }
        const uint32_t r = type == bits_t ? id : next++;
        put(198 /* OpBitwiseXor */, {bits_t, r, bits, zeros});
        if (type != bits_t) put(124 /* OpBitcast */, {type, id, r});
    };
    out.insert(out.end(), words.begin(), words.begin() + 5);
    bool caps = false;
    uint32_t end_zero = 0;
    for (size_t i = 5; i < words.size();) {
        const uint32_t n = words[i] >> 16, op = words[i] & 0xffffu;
        const uint32_t* w = &words[i];
        if (op == 17 && !caps) {
            caps = true;
            if (!has_group) put(17, {61u /* GroupNonUniform */});
            if (!has_quad) put(17, {68u /* GroupNonUniformQuad */});
        }
        if (i == first_fn) {
            if (new_u32) put(21, {u32, 32u, 0u});
            for (uint32_t count = 2; count <= 4; ++count) {
                if (uvec.count(count) != 0) continue;
                uvec[count] = next++;
                put(23 /* OpTypeVector */, {uvec[count], u32, count});
            }
            put(43 /* OpConstant */, {u32, zero, 0u});
            put(43, {u32, one, 1u});
            put(43, {u32, subgroup, 3u});
            if (result.at_end) {
                put(32 /* OpTypePointer */, {ptr, kPrivate, u32});
                put(59 /* OpVariable */, {ptr, word, kPrivate, zero});
            }
        }
        if (result.at_end && i == end) {
            const uint32_t all = next++;
            put(61 /* OpLoad */, {u32, all, word});
            end_zero = swapped_zero(all);
            if (demote_fn != 0) {
                const uint32_t never = next++, call = next++;
                put(171 /* OpINotEqual */, {bool_t, never, end_zero, zero});
                put(57 /* OpFunctionCall */, {void_t, call, demote_fn, never});
            }
        }
        const size_t at = out.size();
        if (op == 248) end_zero = 0;
        if (end_zero != 0 && op == 62 && outputs.count(w[1]) != 0) {
            const uint32_t value = next++;
            with_zero(outputs[w[1]], value, w[2], end_zero, false);
            const size_t store_at = out.size();
            out.insert(out.end(), w, w + n);
            out[store_at + 2] = value;
        } else if (result.at_end && image_writes != 0 && op == 99 && n >= 4 && texel_type(w[3]) != 0) {
            // The word as it is here through a swap of its own, into the texel that is written.
            const uint32_t so_far = next++;
            put(61 /* OpLoad */, {u32, so_far, word});
            const uint32_t z = swapped_zero(so_far), texel = next++;
            with_zero(texel_type(w[3]), texel, w[3], z, false);
            const size_t write_at = out.size();
            out.insert(out.end(), w, w + n);
            out[write_at + 3] = texel;
        } else if (is_read(op, n, w)) {
            const auto use = read_use.find(w[2]);
            const uint32_t k = use == read_use.end() ? 0 : use->second;
            out.insert(out.end(), w, w + n);
            if (result.at_end) {
                const uint32_t bits = component_bits(w[2], w[1], k), before = next++, after = next++;
                put(61, {u32, before, word});
                put(197 /* OpBitwiseOr */, {u32, after, before, bits});
                put(62 /* OpStore */, {word, after});
            } else {
                const uint32_t raw = next++;
                out[at + 2] = raw;
                with_zero(w[1], w[2], raw, swapped_zero(component_bits(raw, w[1], k)), true);
            }
        } else {
            out.insert(out.end(), w, w + n);
            if (op == 15 && result.at_end && words[1] >= 0x00010400u) {  // SPIR-V 1.4: every variable is listed
                out.push_back(word);
                out[at] = ((n + 1) << 16) | op;
            }
        }
        i += n;
    }
    out[3] = next;
    words.swap(out);
    return result;
}

}  // namespace machlator::gfx::metal
