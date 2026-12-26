#pragma once

// Vertex work of a render pass beside the fragment work of the pass before it (Arm's Mali, MACHLATOR_PASS_OVERLAP=1).
//
// A tile-based GPU works a pass off in two steps: the vertices of all its draws first, then the tiles. Arm's drivers run the
// two on queues of their own (PanVK too: its VERTEX_TILER and FRAGMENT subqueues, src/panfrost/vulkan/csf/
// panvk_vX_cmd_buffer.c, add_execution_dependency), so the vertices of a pass can be done while the tiles of the pass
// before are still being drawn - unless a dependency says "vertex shaders wait for fragment work". The external dependencies
// of the runtime's render passes say that for every pass, because shaders reach everything through descriptor tables and
// addresses, and nobody knows at the beginning of a pass what its draws will read.
//
// What a vertex stage can get from earlier fragment work, and nothing else:
//   * texels of an attachment or of an image a fragment shader wrote: only if the vertex function reads images;
//   * bytes a fragment shader wrote (also as indices, indirect arguments, attributes): only if one did, since the last
//     dependency that made the vertices wait.
// And a vertex function that writes memory must not overtake fragment shaders that still read it.
// Everything else (compute, copies, the vertex shaders of earlier passes) keeps its dependency. A pass begins without the
// wait ("overlapping") only where the pass before it is the last thing recorded; should one of its draws need the wait
// after all, the pass is ended and begun again with it (its attachments are stored and loaded: once, for a target the
// history does not know that way).
//
// This part decides; it knows no Vulkan (tests/test_metal_logic/pass_overlap_test.cpp). metal_runtime*: not a part of the
// translator (tools/translator_id.py), a change here leaves the shader cache alone.

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace machlator::gfx::metal::pass_overlap {

// What a shader does to memory other shaders see. kNotLooked is not an answer: whoever asks takes it as "both".
enum Access : uint8_t { kNotLooked = 0, kLooked = 1, kReadsImages = 2, kWritesMemory = 4 };
constexpr uint8_t kAll = kLooked | kReadsImages | kWritesMemory;

// Read from the SPIR-V, on the safe side: an image instruction of any kind but a question about its size counts as a read, an
// atomic or a store through a pointer that is not known to lead to the shader's own variables as a write.
inline uint8_t access_of(const std::vector<uint32_t>& spv) {
    if (spv.size() < 6 || spv[0] != 0x07230203u) return kAll;
    std::unordered_map<uint32_t, uint32_t> storage;  // pointer type -> storage class
    std::unordered_map<uint32_t, uint32_t> type_of;  // pointer -> its type
    std::vector<uint32_t> stores;
    uint8_t found = kLooked;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t op = spv[i] & 0xFFFF, wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size()) return kAll;
        const uint32_t* a = &spv[i + 1];
        switch (op) {
            case 32:  // OpTypePointer
            case 39:  // OpTypeForwardPointer
                if (wc >= 3) storage[a[0]] = a[1];
                break;
            case 1: case 12: case 55: case 57: case 59: case 61: case 65: case 66: case 67: case 70: case 83: case 120:
            case 124: case 169: case 245:
                // OpUndef, OpExtInst, FunctionParameter, FunctionCall, Variable, Load, access chains, CopyObject,
                // ConvertUToPtr, Bitcast, Select, Phi: what can make a pointer. Any other one is not known: a write.
                if (wc >= 3) type_of[a[1]] = a[0];
                break;
            case 62: case 63: case 64:  // OpStore, OpCopyMemory, OpCopyMemorySized: the target first
                if (wc >= 2) stores.push_back(a[0]);
                break;
            case 60:  // OpImageTexelPointer: for an atomic
                found |= kReadsImages | kWritesMemory;
                break;
            case 99:                                      // OpImageWrite
            case 318: case 319:                           // OpAtomicFlagTestAndSet, OpAtomicFlagClear
            case 5614: case 5615: case 6035:              // OpAtomicFMinEXT, OpAtomicFMaxEXT, OpAtomicFAddEXT
                found |= kWritesMemory;
                break;
            default:
                // OpImageSampleImplicitLod .. OpImageRead, OpImageSparse*
                if ((op >= 87 && op <= 98) || (op >= 305 && op <= 316) || op == 320) found |= kReadsImages;
                if (op >= 227 && op <= 242) found |= kWritesMemory;  // OpAtomicLoad .. OpAtomicXor
                break;
        }
        i += wc;
    }
    for (const uint32_t p : stores) {
        const auto t = type_of.find(p);
        const auto s = t != type_of.end() ? storage.find(t->second) : storage.end();
        const bool own = s != storage.end() && (s->second == 7 /*Function*/ || s->second == 6 /*Private*/ ||
                                                s->second == 3 /*Output*/);
        if (!own) return found | kWritesMemory;
    }
    return found;
}

inline bool vertices_wait(uint8_t vertex_access) {
    return vertex_access == kNotLooked || (vertex_access & (kReadsImages | kWritesMemory)) != 0;
}
inline bool fragments_write(uint8_t fragment_access) {
    return fragment_access == kNotLooked || (fragment_access & kWritesMemory) != 0;
}

// One command buffer: may the next pass begin without its vertices waiting for the fragment work before it?
class Chain {
public:
    // Between the end of the last pass and now something else was recorded, or that pass left more than its attachments
    // (query results, copies): the next pass waits.
    void other_work() { open_ = false; }
    // A fragment shader of the pass being recorded writes memory: no later vertex stage may overtake it. A pass that began
    // with the wait does not help here, it waited for the work before itself.
    void fragments_wrote() { open_ = false; }
    void pass_began(bool overlapping) {
        if (!overlapping) open_ = true;
    }
    bool may_overlap() const { return open_; }

private:
    bool open_ = false;
};

// Which passes had a draw that needs the wait, by their attachments. A pass never seen begins with the wait and is looked at;
// one that needed it keeps it for the next kHold times, so that a pass that needs it now and then is not begun twice over
// and over. Views that are made anew for every frame are never known: they wait, as without all this.
class History {
public:
    static constexpr uint8_t kHold = 32;
    static constexpr size_t kMost = 4096;

    bool may_overlap(uint64_t pass) const {
        const auto it = holds_.find(pass);
        return it != holds_.end() && it->second == 0;
    }
    void ended(uint64_t pass, bool needed_wait) {
        if (holds_.size() >= kMost && holds_.find(pass) == holds_.end()) holds_.clear();
        const auto [it, first] = holds_.try_emplace(pass, uint8_t{0});
        if (needed_wait) {
            it->second = kHold;
        } else if (!first && it->second > 0) {
            --it->second;
        }
    }

private:
    std::unordered_map<uint64_t, uint8_t> holds_;
};

}  // namespace machlator::gfx::metal::pass_overlap