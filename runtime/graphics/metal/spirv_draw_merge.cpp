#include "spirv_draw_merge.hpp"

#include <algorithm>
#include <initializer_list>
#include <unordered_map>
#include <unordered_set>

namespace machlator::gfx::metal {
namespace {

using Words = std::vector<uint32_t>;

enum : uint16_t {
    kExtInst = 12, kEntryPoint = 15, kTypeInt = 21, kTypeVector = 23, kTypeStruct = 30, kTypePointer = 32, kConstant = 43, kFunction = 54,
    kFunctionCall = 57, kVariable = 59, kLoad = 61, kStore = 62, kCopyMemory = 63, kCopyMemorySized = 64, kAccessChain = 65,
    kInBoundsAccessChain = 66, kDecorate = 71,
    kMemberDecorate = 72, kConstruct = 80, kExtract = 81, kCopyObject = 83, kUConvert = 113, kConvertUToPtr = 120,
    kBitcast = 124, kIAdd = 128, kISub = 130, kIMul = 132, kSelect = 169, kULessThan = 176, kShiftRight = 194,
    kBitOr = 197, kBitAnd = 199, kLabel = 248, kSwitch = 251,
};
enum : uint32_t { kPushConstant = 9, kPhysical = 5349, kBuiltIn = 11, kInput = 1, kLocation = 30, kInstanceIndex = 43, kBaseInstance = 4425 };
constexpr uint32_t kVsArgsMember = 0, kBuffer7Member = 12, kBuffer8At = 64;  // PushConstantsData, StageArgs

void emit(Words& dst, uint16_t op, std::initializer_list<uint32_t> ops) {
    dst.push_back((static_cast<uint32_t>(ops.size() + 1) << 16) | op);
    dst.insert(dst.end(), ops);
}

struct Module {
    struct Inst {
        size_t off;
        uint16_t op, wc;
    };
    struct Type2 {
        uint32_t a, b;
    };
    const Words& w;
    std::vector<Inst> insts;
    std::unordered_map<uint32_t, uint32_t> uints, ulongs;  // constant id -> value (uints: int as well; ulongs: below 2^32)
    std::unordered_map<uint32_t, uint32_t> vec4s;          // id of a 4-component vector type -> component type
    std::unordered_map<uint32_t, Type2> pointers;          // id -> storage class, pointee
    uint32_t uint_t = 0, int_t = 0, ulong_t = 0;
    uint32_t push_var = 0, push_struct = 0, push_ulong_ptr = 0;

    explicit Module(const Words& words) : w(words) {}
    const uint32_t* at(const Inst& i) const { return w.data() + i.off; }

    bool parse() {
        if (w.size() < 5 || w[0] != 0x07230203u) return false;
        for (size_t off = 5; off < w.size();) {
            const auto wc = static_cast<uint16_t>(w[off] >> 16);
            const auto op = static_cast<uint16_t>(w[off] & 0xffff);
            if (wc == 0 || wc > w.size() - off) return false;
            const uint32_t* p = w.data() + off;
            insts.push_back({off, op, wc});
            off += wc;
            if (op == kTypeInt && wc == 4 && p[3] == 0) {
                if (p[2] == 64) ulong_t = p[1];
                if (p[2] == 32) uint_t = p[1];
            }
            if (op == kTypeInt && wc == 4 && p[3] == 1 && p[2] == 32) int_t = p[1];
            if (op == kTypeVector && wc == 4 && p[3] == 4) vec4s[p[1]] = p[2];
            if (op == kTypePointer && wc == 4) pointers[p[1]] = {p[2], p[3]};
            if (op == kConstant && wc == 4 && (p[1] == uint_t || p[1] == int_t)) uints[p[2]] = p[3];
            if (op == kConstant && wc == 5 && p[1] == ulong_t && p[4] == 0) ulongs[p[2]] = p[3];
            if (op == kVariable && wc >= 4 && p[3] == kPushConstant) {
                if (push_var) return false;
                push_var = p[2];
                push_struct = pointers.count(p[1]) ? pointers[p[1]].b : 0;
            }
        }
        for (const auto& [id, t] : pointers) {
            if (t.a == kPushConstant && t.b == ulong_t) push_ulong_ptr = id;
        }
        return push_var && push_struct && uint_t && ulong_t && push_ulong_ptr;
    }
    // The push constant member an access chain names, or -1.
    int64_t push_member(const Inst& i) const {
        if (!is_chain(i.op) || i.wc < 5 || at(i)[3] != push_var) return -1;
        const auto c = uints.find(at(i)[4]);
        return c == uints.end() ? -2 : static_cast<int64_t>(c->second);
    }
    static bool is_chain(uint16_t op) { return op == kAccessChain || op == kInBoundsAccessChain; }
    // Does the instruction take one of these pointers as it is, not a part of what it points to? The ways SPIR-V has for a
    // logical pointer; an access chain is not among them.
    template <class Which>
    bool takes(const Inst& i, Which&& which) const {
        const uint32_t* p = at(i);
        switch (i.op) {
            case kLoad: case kCopyObject: return which(p[3]);
            case kStore: case kCopyMemory: case kCopyMemorySized: return which(p[1]) || which(p[2]);
            case kFunctionCall:
                for (uint16_t k = 4; k < i.wc; ++k) {
                    if (which(p[k])) return true;
                }
                return false;
            default: return false;
        }
    }
};

// Instructions with no effect but their result. The rest keeps everything it names alive.
bool pure(uint16_t op) {
    switch (op) {
        case kLoad: case kAccessChain: case kInBoundsAccessChain: case kConstruct: case kExtract: case kCopyObject: case kUConvert: case kConvertUToPtr:
        case kBitcast: case kIAdd: case kISub: case kIMul: case kSelect: case kULessThan: case kShiftRight: case kBitOr:
        case kBitAnd: return true;
        default: return false;
    }
}

}  // namespace

uint32_t spirv_live_push_buffers(const Words& in, uint32_t first_member) {
    Module m(in);
    if (!m.parse()) return 0xFF;
    std::unordered_set<uint32_t> live;
    size_t first = 0;
    while (first < m.insts.size() && m.insts[first].op != kFunction) ++first;
    // Backwards until nothing changes: a loop's phi can name a value defined further down. A literal taken for an id
    // only keeps more alive.
    for (size_t before = SIZE_MAX; before != live.size();) {
        before = live.size();
        for (size_t n = m.insts.size(); n-- > first;) {
            const auto& i = m.insts[n];
            const uint32_t* p = m.at(i);
            if (pure(i.op) && !live.count(p[2])) continue;
            for (uint16_t k = 1; k < i.wc; ++k) {
                if (pure(i.op) && k == 2) continue;
                live.insert(p[k]);
            }
        }
    }
    uint32_t mask = 0;
    for (const auto& i : m.insts) {
        if (m.takes(i, [&](uint32_t id) { return id == m.push_var; })) return 0xFF;  // the whole block
        const int64_t member = m.push_member(i);
        if (member == -1 || !live.count(m.at(i)[2])) continue;
        if (member == -2) return 0xFF;
        if (member >= first_member && member < first_member + 8) mask |= 1u << (member - first_member);
    }
    return mask;
}

bool spirv_make_draw_merge(const Words& in, uint32_t table_offset, uint32_t attr_location, Words& out, std::string& why) {
    const auto fail = [&why](const char* reason) {
        why = reason;
        return false;
    };
    Module m(in);
    if (!m.parse()) return fail("no push constant block of the expected kind");
    std::unordered_set<uint32_t> located;  // variables decorated with the attribute's location, inputs or outputs
    std::unordered_map<uint32_t, uint32_t> input_t;  // input variable -> its type
    uint32_t instance_var = 0, base_var = 0, members = 0, last_offset = 0, attr_var = 0, attr_t = 0;
    for (const auto& i : m.insts) {
        const uint32_t* p = m.at(i);
        if (i.op == kDecorate && i.wc == 4 && p[2] == kBuiltIn) {
            if (p[3] == kInstanceIndex) instance_var = p[1];
            if (p[3] == kBaseInstance) base_var = p[1];
        }
        if (i.op == kVariable && p[3] == kInput) {
            input_t[p[2]] = m.pointers.count(p[1]) ? m.pointers[p[1]].b : 0;
            if (located.count(p[2])) {
                attr_var = p[2];
                attr_t = input_t[p[2]];
            }
        }
        if (i.op == kDecorate && i.wc == 4 && p[2] == kLocation && p[3] == attr_location) located.insert(p[1]);
        if (i.op == kTypeStruct && p[1] == m.push_struct) members = i.wc - 2;
        if (i.op == kMemberDecorate && i.wc == 5 && p[1] == m.push_struct && p[3] == 35) {
            if (p[2] < 21 && p[4] != p[2] * 8) return fail("another push constant layout");
            last_offset = std::max(last_offset, p[4]);
        }
    }
    if (!instance_var || !base_var) return fail("no InstanceIndex or BaseInstance");
    const uint32_t index_t = input_t[instance_var];
    if (index_t == 0 || index_t != input_t[base_var] || (index_t != m.uint_t && index_t != m.int_t)) {
        return fail("InstanceIndex and BaseInstance of different types");
    }
    const bool attr_vec4 = m.vec4s.count(attr_t) != 0;  // missing components read as 0, 0, 1
    if (attr_vec4) attr_t = m.vec4s[attr_t];
    if (attr_location != kNoMergeAttr && (!attr_var || (attr_t != m.uint_t && attr_t != m.int_t))) {
        return fail("the per-draw attribute is not a 32-bit integer input");
    }
    if (members < 13 || last_offset >= table_offset) return fail("another push constant layout");

    // What is replaced: loads of buffer 7's address, and args + 64 (where buffer 8's address is).
    std::unordered_set<uint32_t> chain_args, chain_b7, args;
    std::unordered_set<size_t> load_b7, add_b8, load_instance, load_attr;
    uint32_t entry = 0, function = 0;
    for (const auto& i : m.insts) {
        const uint32_t* p = m.at(i);
        if (i.op == kEntryPoint) {
            if (entry) return fail("more than one entry point");
            entry = p[2];
        }
        if (i.op == kFunction) {
            if (!function && p[2] != entry) return fail("the entry point is not the first function");
            function = p[2];
        }
        const int64_t member = m.push_member(i);
        if (member == -2) return fail("push constants indexed dynamically");
        if (m.takes(i, [&](uint32_t id) { return id == m.push_var; })) return fail("the push constants as a whole");
        if (i.op != kLoad && m.takes(i, [&](uint32_t id) {
                return id == instance_var || (attr_var && id == attr_var) || chain_args.count(id) || chain_b7.count(id);
            })) {
            return fail("a pointer to what is to be replaced is handed on");
        }
        // The new values are made in the entry point; a helper function does not see them.
        if (function != entry && (member == kVsArgsMember || member == kBuffer7Member || (i.op == kLoad && (p[3] == instance_var || (attr_var && p[3] == attr_var))))) {
            return fail("a helper function reads what is to be replaced");
        }
        if (member == kVsArgsMember) chain_args.insert(p[2]);
        if (member == kBuffer7Member) chain_b7.insert(p[2]);
        if (i.op == kLoad && (chain_args.count(p[3]) || chain_b7.count(p[3])) && p[1] != m.ulong_t) return fail("another push constant layout");
        if (i.op == kLoad && chain_args.count(p[3])) args.insert(p[2]);
        if (i.op == kLoad && chain_b7.count(p[3])) load_b7.insert(i.off);
        if (i.op == kLoad && p[3] == instance_var) load_instance.insert(i.off);
        if (i.op == kLoad && attr_var && p[3] == attr_var) load_attr.insert(i.off);
        if (Module::is_chain(i.op) && attr_var && p[3] == attr_var) return fail("the per-draw attribute through a pointer");
        if (Module::is_chain(i.op) && p[3] == instance_var) return fail("InstanceIndex through a pointer");
        // The table's address may only be used as address + constant: anything else could reach buffer 8's slot.
        for (uint16_t k = 1; k < i.wc; ++k) {
            if (i.op == kLoad && k == 2) continue;
            if (i.op == kExtInst && k == 4) continue;  // the function's number (Fma is 50, as the table's address can be)
            if (i.op == kSwitch && k > 1) continue;    // the cases' numbers, and labels
            if (!args.count(p[k])) continue;  // what comes before the functions names none of them
            if (i.op == kExtract) continue;   // literals
            const auto c = i.op == kIAdd && i.wc == 5 ? m.ulongs.find(p[k == 3 ? 4 : 3]) : m.ulongs.end();
            if (c == m.ulongs.end()) return fail("the argument table is not read at constant offsets");
            if (c->second == kBuffer8At) add_b8.insert(i.off);
            else if (c->second < 256) return fail("reads another buffer address of the argument table");
        }
    }
    if (load_b7.empty() && add_b8.empty()) return fail("reads neither buffer 7 nor buffer 8");

    uint32_t bound = in[3], psb_ulong_ptr = 0, psb_attr_ptr = 0;
    for (const auto& [id, t] : m.pointers) {
        if (t.a == kPhysical && t.b == m.ulong_t) psb_ulong_ptr = id;
        if (attr_t && t.a == kPhysical && t.b == attr_t) psb_attr_ptr = id;
    }
    const uint32_t c_member = bound++, c_entry = bound++, c_8 = bound++, c_16 = bound++, c_zero = bound++, c_one = bound++;
    const bool new_ptr = psb_ulong_ptr == 0;
    if (new_ptr) psb_ulong_ptr = bound++;
    const bool new_attr_ptr = attr_t && psb_attr_ptr == 0;
    if (new_attr_ptr) psb_attr_ptr = bound++;
    const uint32_t v_b7 = bound++, v_b8_at = bound++, v_attr_ptr = bound++;

    out.assign(in.begin(), in.begin() + 5);
    bool in_function = false, prologue_done = false;
    for (const auto& i : m.insts) {
        const uint32_t* p = m.at(i);
        if (i.op == kFunction && !in_function) {
            in_function = true;
            emit(out, kConstant, {m.uint_t, c_member, members});
            emit(out, kConstant, {m.uint_t, c_entry, 32});
            emit(out, kConstant, {m.ulong_t, c_8, 8, 0});
            emit(out, kConstant, {m.ulong_t, c_16, 16, 0});
            if (attr_vec4) {
                emit(out, kConstant, {attr_t, c_zero, 0});
                emit(out, kConstant, {attr_t, c_one, 1});
            }
            if (new_ptr) emit(out, kTypePointer, {psb_ulong_ptr, kPhysical, m.ulong_t});
            if (new_attr_ptr) emit(out, kTypePointer, {psb_attr_ptr, kPhysical, attr_t});
        }
        if (in_function && !prologue_done && i.op != kFunction && i.op != 55 && i.op != kLabel && i.op != kVariable &&
            i.op != 8 && i.op != 317) {
            prologue_done = true;
            const uint32_t ii = bound++, bi = bound++, n = bound++, off = bound++, off64 = bound++, tp = bound++, table = bound++,
                           at_entry = bound++, ptr = bound++;
            emit(out, kLoad, {index_t, ii, instance_var});
            emit(out, kLoad, {index_t, bi, base_var});
            emit(out, kISub, {m.uint_t, n, ii, bi});
            emit(out, kIMul, {m.uint_t, off, n, c_entry});
            emit(out, kUConvert, {m.ulong_t, off64, off});
            emit(out, kAccessChain, {m.push_ulong_ptr, tp, m.push_var, c_member});
            emit(out, kLoad, {m.ulong_t, table, tp});
            emit(out, kIAdd, {m.ulong_t, at_entry, table, off64});
            emit(out, kConvertUToPtr, {psb_ulong_ptr, ptr, at_entry});
            emit(out, kLoad, {m.ulong_t, v_b7, ptr, 2, 8});
            emit(out, kIAdd, {m.ulong_t, v_b8_at, at_entry, c_8});
            if (attr_t) {
                const uint32_t at = bound++, at_ptr = bound++, addr = bound++;
                emit(out, kIAdd, {m.ulong_t, at, at_entry, c_16});
                emit(out, kConvertUToPtr, {psb_ulong_ptr, at_ptr, at});
                emit(out, kLoad, {m.ulong_t, addr, at_ptr, 2, 8});
                emit(out, kConvertUToPtr, {psb_attr_ptr, v_attr_ptr, addr});
            }
        }
        if (i.op == kTypeStruct && p[1] == m.push_struct) {
            out.push_back((static_cast<uint32_t>(i.wc + 1) << 16) | kTypeStruct);
            out.insert(out.end(), p + 1, p + i.wc);
            out.push_back(m.ulong_t);
        } else if (load_b7.count(i.off)) {
            emit(out, kCopyObject, {p[1], p[2], v_b7});
        } else if (add_b8.count(i.off)) {
            emit(out, kCopyObject, {p[1], p[2], v_b8_at});
        } else if (load_attr.count(i.off)) {
            if (attr_vec4) {
                const uint32_t x = bound++;
                emit(out, kLoad, {attr_t, x, v_attr_ptr, 2, 4});
                emit(out, kConstruct, {p[1], p[2], x, c_zero, c_zero, c_one});
            } else {
                emit(out, kLoad, {p[1], p[2], v_attr_ptr, 2, 4});
            }
        } else if (load_instance.count(i.off)) {
            emit(out, kLoad, {p[1], p[2], base_var});
        } else {
            out.insert(out.end(), p, p + i.wc);
        }
        // Beside the block's other member decorations (the first one is enough: their order is free).
        if (i.op == kMemberDecorate && p[1] == m.push_struct && p[2] == 0 && p[3] == 35) {
            emit(out, kMemberDecorate, {m.push_struct, members, 35, table_offset});
        }
    }
    out[3] = bound;
    return true;
}

}  // namespace machlator::gfx::metal
