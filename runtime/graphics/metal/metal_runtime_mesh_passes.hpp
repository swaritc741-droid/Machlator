#pragma once

// A mesh function whose threadgroup has more threads than the graphics driver takes: the same work by fewer threads, each of
// which does it several times (SPIR-V in, SPIR-V out).
//
// Metal takes 1024 threads a threadgroup, Vulkan promises 128, and Turnip has just these on Adreno 8xx. Apple's Metal Shader
// Converter makes a hull and domain shader (Direct3D's tessellation) into an object and a mesh function with one thread for each
// vertex, 224 or 256 of them. The whole ground of Assassin's Creed Shadows is drawn so, and was left out: one saw through it.
//
// Such threads do not wait for one another, so one can do the work of several in turn. The translator (air_lower_mesh.cpp, a
// count set after the outputs) puts all of a function's own work between two places it adds itself:
//
//     count = 0; barrier; SetMeshOutputs(the limits);  WORK;  barrier; the gathered indices go out; return
//
// WORK becomes a function of its own and is called once a pass, with the numbers of another thread each time. The two ends
// stay as they are, once a thread. Where the count is known from the start (CountAhead there), the function begins with
//
//     SetMeshOutputs(what is worked out from the payload, the buffers and the threadgroup's place);  WORK;  return
//
// and that is worked out once, ahead of the passes; the second barrier and the indices are there only if they were gathered.
// A function of any other form is left alone, and `why_not` says why.
//
// Its threads may ask their SIMD-group: the least value in it, which of its threads are at work, a thread's own place in it. In
// each pass a wave of the driver holds other threads, but always whole ones of this pass, and Metal does not say which threads
// make a SIMD-group. (The near ground of that game goes through its materials so, one for all threads of a wave at a time.) The
// passes begin at whole waves then, so that a thread's place in its wave follows from its number as before. Which SIMD-group it
// is and how many there are would be told again in each pass: a function that uses this is left alone.
//
// No Vulkan here: tests/test_shaders/mesh_exec_test.py draws with both forms and compares the pictures.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace machlator::gfx::metal {

namespace mesh_passes_detail {
// Does word `w` (1 = the first behind the opcode) of a function's instruction name an id? Numbers written out must not be
// taken for one: 38 is UMin's number in OpExtInst, and may be the id of anything.
constexpr bool names_an_id(uint32_t op, uint32_t w) {
    switch (op) {
        case 12 /* OpExtInst */: return w != 4;
        case 54 /* OpFunction */: return w != 3;
        case 59 /* OpVariable */: return w != 3;
        case 61 /* OpLoad */: return w < 4;
        case 62 /* OpStore */: case 63 /* OpCopyMemory */: return w < 3;
        case 68 /* OpArrayLength */: return w < 4;
        case 79 /* OpVectorShuffle */: case 82 /* OpCompositeInsert */: return w < 5;
        case 81 /* OpCompositeExtract */: return w < 4;
        case 246 /* OpLoopMerge */: return w < 3;
        case 247 /* OpSelectionMerge */: return w < 2;
        case 250 /* OpBranchConditional */: return w < 4;
        case 251 /* OpSwitch */: return w < 3;
        case 342 /* OpGroupNonUniformBallotBitCount */: return w != 4;
        default:
            if (op >= 349 && op <= 364) return w != 4;  // OpGroupNonUniformIAdd .. LogicalXor: which kind of sum
            return !((op >= 87 && op <= 99) || (op >= 305 && op <= 320)) || w < 5;  // image reads and writes: operands named by a mask
    }
}
}  // namespace mesh_passes_detail

struct MeshPasses {
    uint32_t threads = 0;  // of a threadgroup now, in a row: {threads, 1, 1}
    uint32_t passes = 0;   // 0: `spv` is as it was
    const char* why_not = nullptr;
};

// The waves translated shaders run in (VulkanContext::wave64_stage_pnext).
inline constexpr uint32_t kMeshPassWave = 64;

// `size`: the threadgroup Metal was told. `most`: the threads the driver takes.
inline MeshPasses fold_mesh_threads(std::vector<uint32_t>& spv, const uint32_t (&size)[3], uint32_t most) {
    enum Op : uint32_t {
        kEntryPoint = 15, kTypeVoid = 19, kTypeBool = 20, kTypeInt = 21, kTypeVector = 23, kTypePointer = 32, kTypeFunction = 33,
        kConstant = 43, kConstantComposite = 44, kSpecConstant = 50, kSpecConstantComposite = 51, kSpecConstantOp = 52, kFunction = 54, kFunctionEnd = 56,
        kFunctionCall = 57, kVariable = 59, kLoad = 61, kStore = 62, kAccessChain = 65, kInBoundsAccessChain = 66, kDecorate = 71, kCompositeConstruct = 80, kCompositeExtract = 81, kIAdd = 128, kIMul = 132,
        kUDiv = 134, kUMod = 137, kULessThan = 176, kBitwiseAnd = 199, kControlBarrier = 224, kMemoryBarrier = 225, kPhi = 245, kLoopMerge = 246,
        kSelectionMerge = 247, kLabel = 248, kBranch = 249, kBranchConditional = 250, kReturn = 253, kSetMeshOutputs = 5295,
    };
    using mesh_passes_detail::names_an_id;
    constexpr uint32_t kPrivate = 6, kMeshModel = 5365, kDecSpecId = 1, kDecBuiltIn = 11;
    constexpr uint32_t kWorkgroupSize = 25, kWorkgroupId = 26, kLocalId = 27, kGlobalId = 28, kLocalIndex = 29;
    constexpr uint32_t kMostPasses = 8;

    MeshPasses out;
    const auto no = [&](const char* why) {
        out = MeshPasses{};
        out.why_not = why;
        return out;
    };
    const uint64_t all = uint64_t{size[0]} * size[1] * size[2];
    if (all == 0 || most == 0 || spv.size() < 5) return no("no threads");
    if (all > uint64_t{most} * kMostPasses) return no("too many threads for passes");
    const uint32_t total = static_cast<uint32_t>(all), passes = (total + most - 1) / most;
    uint32_t threads = (total + passes - 1) / passes;

    // --- What the module has
    struct In {
        size_t at;
        uint32_t op, wc;
    };
    std::vector<In> ins;
    for (size_t i = 5; i < spv.size();) {
        const uint32_t wc = spv[i] >> 16;
        if (wc == 0 || i + wc > spv.size()) return no("not a module");
        ins.push_back({i, spv[i] & 0xFFFF, wc});
        i += wc;
    }
    const auto arg = [&](const In& in, uint32_t k) { return in.wc > k + 1 ? spv[in.at + 1 + k] : 0u; };
    uint32_t entry = 0, t_void = 0, t_bool = 0, t_u32 = 0, t_v3 = 0, t_fn = 0;
    size_t entry_in = 0, first_fn = ins.size();
    std::unordered_map<uint32_t, uint32_t> builtin, built_by, words, private_ptr;  // id -> built-in, built-in -> id, value -> constant, type -> pointer
    std::unordered_set<uint32_t> size_ids;  // the WorkgroupSize and its three parts
    // Private variables that begin with a value, and pointers into them: constant tables, as long as nothing writes there. Those
    // that begin with none are a function's local variables (mesh_declare): what the pass before left is as good as nothing.
    std::unordered_set<uint32_t> tables;
    for (size_t k = 0; k < ins.size(); ++k) {
        const In& in = ins[k];
        if (in.op == kFunction) {
            first_fn = k;
            break;
        }
        switch (in.op) {
            case kEntryPoint:
                if (entry || arg(in, 0) != kMeshModel) return no("not one mesh function");
                entry = arg(in, 1);
                entry_in = k;
                break;
            case kDecorate:
                if (arg(in, 1) == kDecBuiltIn) {
                    builtin[arg(in, 0)] = arg(in, 2);
                    built_by[arg(in, 2)] = arg(in, 0);
                } else if (arg(in, 1) == kDecSpecId && arg(in, 2) < 3) {
                    size_ids.insert(arg(in, 0));
                }
                break;
            case kTypeVoid: t_void = arg(in, 0); break;
            case kTypeBool: t_bool = arg(in, 0); break;
            case kTypeInt:
                if (arg(in, 1) == 32 && arg(in, 2) == 0) t_u32 = arg(in, 0);
                break;
            case kTypeVector:
                if (arg(in, 1) == t_u32 && arg(in, 2) == 3) t_v3 = arg(in, 0);
                break;
            case kTypePointer:
                if (arg(in, 1) == kPrivate) private_ptr[arg(in, 2)] = arg(in, 0);
                break;
            case kTypeFunction:
                if (in.wc == 3 && arg(in, 1) == t_void) t_fn = arg(in, 0);
                break;
            case kVariable:
                if (arg(in, 2) == kPrivate && in.wc > 4) tables.insert(arg(in, 1));
                break;
            case kConstant:
                if (in.wc == 4 && arg(in, 0) == t_u32) words.emplace(arg(in, 2), arg(in, 1));
                break;
            case kSpecConstantOp:
                for (uint32_t a = 3; a + 1 < in.wc; ++a) {
                    if (size_ids.count(arg(in, a))) return no("a constant made of the threadgroup's size");
                }
                break;
            default: break;
        }
    }
    const uint32_t size_id = built_by.count(kWorkgroupSize) ? built_by[kWorkgroupSize] : 0;
    const uint32_t in_index = built_by.count(kLocalIndex) ? built_by[kLocalIndex] : 0;
    const uint32_t in_group = built_by.count(kWorkgroupId) ? built_by[kWorkgroupId] : 0;
    if (!entry || !size_id || !in_index || !in_group || !t_void || !t_bool || !t_u32 || !t_v3 || !t_fn) return no("a part is missing");
    size_ids.insert(size_id);

    // --- The function: its two ends
    size_t fn = 0, fn_end = 0;
    for (size_t k = first_fn; k < ins.size() && !fn_end; ++k) {
        if (ins[k].op == kFunction && arg(ins[k], 1) == entry) fn = k;
        if (fn && ins[k].op == kFunctionEnd) fn_end = k;
    }
    if (!fn_end) return no("no function");
    size_t set = 0, returns = 0, last = 0;
    for (size_t k = fn; k < fn_end; ++k) {
        if (ins[k].op == kSetMeshOutputs) {
            if (set) return no("outputs announced in several places");
            set = k;
        }
        if (ins[k].op == kReturn) {
            ++returns;
            last = k;
        }
    }
    if (set < fn + 3) return no("outputs announced on the way");
    for (size_t k = fn + 2; k < set; ++k) {
        if (ins[k].op == kLabel) return no("outputs announced on the way");  // not in the first block
    }
    const bool waits = ins[set - 1].op == kControlBarrier && ins[set - 2].op == kStore;  // count = 0; barrier
    const size_t head_at = waits ? set - 2 : set;                                        // the first of its beginning
    const bool gathers = last >= set + 5 && ins[last - 1].op == kFunctionCall && ins[last - 3].op == kLoad && ins[last - 4].op == kControlBarrier;
    if (returns != 1 || last + 1 != fn_end || (waits && (!gathers || arg(ins[last - 3], 2) != arg(ins[set - 2], 0)))) {
        return no("no common end");
    }
    const size_t tail = gathers ? last - 4 : last;  // barrier, load, min, call; the return follows
    const uint32_t index_fn = gathers ? arg(ins[last - 1], 2) : 0;
    std::unordered_set<uint32_t> globals;
    std::unordered_map<uint32_t, uint32_t> storage;  // of variables
    for (size_t k = 0; k < first_fn; ++k) {
        const uint32_t op = ins[k].op;
        if (op == kConstant || op == 46 /* OpConstantNull */ || op == kVariable) globals.insert(arg(ins[k], 1));
        if (op == kVariable) storage[arg(ins[k], 1)] = arg(ins[k], 2);
    }
    if (waits) {
        for (const uint32_t v : {arg(ins[set - 2], 0), arg(ins[set - 2], 1), arg(ins[set], 0), arg(ins[set], 1)}) {
            if (!globals.count(v)) return no("a computed limit");
        }
    }

    // --- What the announced numbers are made of, if not of constants: the same for all threads, and no thread writes it
    std::vector<size_t> made_of;
    if (!waits) {
        std::unordered_map<uint32_t, size_t> here;  // the first block's values
        for (size_t k = fn + 2; k < set; ++k) {
            const uint32_t op = ins[k].op;
            if (op != kStore && op != kControlBarrier && op != kMemoryBarrier && op != 63 /* OpCopyMemory */ && ins[k].wc > 2) here[arg(ins[k], 1)] = k;
        }
        std::unordered_set<uint32_t> asked{arg(ins[set], 0), arg(ins[set], 1)};
        for (size_t k = set; k-- > fn + 2;) {  // what a value needs stands before it
            const In& in = ins[k];
            const uint32_t id = arg(in, 1);
            const auto it = here.find(id);
            if (it == here.end() || it->second != k || !asked.count(id)) continue;
            const bool plain = in.op == 12 || in.op == kAccessChain || in.op == kInBoundsAccessChain || in.op == 67 /* OpPtrAccessChain */ ||
                               (in.op >= 79 && in.op <= 83) || (in.op >= 109 && in.op <= 205);
            if (!plain && in.op != kLoad) return no("a computed limit");
            for (uint32_t w = 3; w < in.wc; ++w) {
                if (!names_an_id(in.op, w)) continue;
                const uint32_t from = spv[in.at + w];
                asked.insert(from);
                if (const auto v = storage.find(from); v != storage.end()) {
                    const auto b = builtin.find(from);
                    const bool same = v->second == 1 /* Input */ ? b != builtin.end() && b->second == kWorkgroupId
                                                                 : v->second != 3 /* Output */ && v->second != 4 /* Workgroup */ &&
                                                                       (v->second != kPrivate || tables.count(from));
                    if (!same) return no("a computed limit");
                }
                if (from != size_id && size_ids.count(from)) return no("a part of the threadgroup's size");
            }
            made_of.push_back(k);
        }
        std::reverse(made_of.begin(), made_of.end());
    }

    // --- Everything between the ends, and the functions it calls
    const auto is_thread_number = [&](uint32_t id) {
        const auto b = builtin.find(id);
        return b != builtin.end() && (b->second == kLocalId || b->second == kGlobalId || b->second == kLocalIndex);
    };
    const auto of_the_wave = [&](uint32_t id) {  // which of the threadgroup's waves, and how many
        const auto b = builtin.find(id);
        return b != builtin.end() && b->second >= 38 && b->second <= 40;  // NumSubgroups, NumEnqueuedSubgroups, SubgroupId
    };
    bool asks_wave = false;
    for (const auto& [id, b] : builtin) asks_wave = asks_wave || b == 41 || (b >= 4416 && b <= 4420);  // a thread's place in its wave
    std::unordered_set<uint32_t> wave;  // values read from them: the translator reads them whether a function asks or not
    uint32_t cur = 0;
    for (size_t k = first_fn; k < ins.size(); ++k) {
        const In& in = ins[k];
        if (in.op == kFunction) cur = arg(in, 1);
        if ((index_fn && cur == index_fn) || (cur == entry && ((k >= head_at && k <= set) || k >= tail))) continue;
        if (in.op == kControlBarrier || in.op == kMemoryBarrier) return no("its threads wait for one another");
        if ((in.op >= 333 && in.op <= 366) || (in.op >= 4421 && in.op <= 4432)) asks_wave = true;  // OpGroupNonUniform*, OpSubgroup*KHR
        if (in.op == kFunctionCall && ((index_fn && arg(in, 2) == index_fn) || arg(in, 2) == entry)) return no("no common end");
        if (in.op == kLoad && of_the_wave(arg(in, 2))) {
            wave.insert(arg(in, 1));
            continue;
        }
        if (in.op == kLoad && is_thread_number(arg(in, 2))) continue;
        if (in.op == kBitwiseAnd || in.op == kCompositeConstruct || in.op == kCompositeExtract) {  // what the translator makes of them ahead of any question
            bool of_it = false;
            for (uint32_t w = 3; w < in.wc; ++w) of_it = of_it || (names_an_id(in.op, w) && wave.count(spv[in.at + w]));
            if (of_it) {
                wave.insert(arg(in, 1));
                continue;
            }
        }
        const bool chain = in.op == kAccessChain || in.op == kInBoundsAccessChain;
        if (chain && tables.count(arg(in, 2))) tables.insert(arg(in, 1));
        for (uint32_t w = 1; w < in.wc; ++w) {
            if (!names_an_id(in.op, w)) continue;
            const uint32_t id = spv[in.at + w];
            // Anything but a read could leave a value there that the thread's next pass would find.
            if (w != 2 && tables.count(id) && !((in.op == kLoad || chain) && w == 3)) return no("it may write to a variable outside its functions");
            if (is_thread_number(id)) return no("a pointer to a thread's number");
            if (wave.count(id) || of_the_wave(id)) return no("it asks which SIMD-group it is in");
            if (id != size_id && size_ids.count(id)) return no("a part of the threadgroup's size");
        }
    }

    if (asks_wave) threads = std::min(most, (threads + kMeshPassWave - 1) / kMeshPassWave * kMeshPassWave);

    // --- New names
    uint32_t bound = spv[3];
    const auto fresh = [&] { return bound++; };
    std::vector<uint32_t> global_code, iface;
    const auto put = [](std::vector<uint32_t>& to, uint32_t op, std::initializer_list<uint32_t> a) {
        to.push_back(static_cast<uint32_t>(a.size() + 1) << 16 | op);
        to.insert(to.end(), a.begin(), a.end());
    };
    const auto word = [&](uint32_t v) {
        const auto [it, made] = words.emplace(v, 0);
        if (made) {
            it->second = fresh();
            put(global_code, kConstant, {t_u32, it->second, v});
        }
        return it->second;
    };
    const uint32_t part[3] = {word(size[0]), word(size[1]), word(size[2])};
    const uint32_t whole = fresh();
    put(global_code, kConstantComposite, {t_v3, whole, part[0], part[1], part[2]});
    std::unordered_map<uint32_t, uint32_t> instead;  // Input variable -> the Private one the work reads
    for (const uint32_t b : {kLocalIndex, kLocalId, kGlobalId}) {
        const auto v = built_by.find(b);
        if (v == built_by.end()) continue;
        const uint32_t t = b == kLocalIndex ? t_u32 : t_v3;
        uint32_t& ptr = private_ptr[t];
        if (!ptr) {
            ptr = fresh();
            put(global_code, kTypePointer, {ptr, kPrivate, t});
        }
        const uint32_t var = fresh();
        put(global_code, kVariable, {ptr, var, kPrivate});
        iface.push_back(var);
        instead[v->second] = var;
    }
    const uint32_t zero = word(0), one = word(1), n_passes = word(passes), n_threads = word(threads), n_total = word(total);

    // --- The new entry function
    const uint32_t work = fresh();
    std::vector<uint32_t> code;
    const auto copy = [&](const In& in) { code.insert(code.end(), &spv[in.at], &spv[in.at] + in.wc); };
    const auto op3 = [&](uint32_t op, uint32_t t, uint32_t a, uint32_t b) {
        const uint32_t r = fresh();
        put(code, op, {t, r, a, b});
        return r;
    };
    copy(ins[fn]);
    const uint32_t start = fresh(), head = fresh(), body = fresh(), run = fresh(), done = fresh(), more = fresh(), end = fresh();
    put(code, kLabel, {start});
    std::unordered_map<uint32_t, uint32_t> again;  // the work keeps the values it reads itself: these are the announcement's
    for (const size_t k : made_of) again[arg(ins[k], 1)] = fresh();
    if (!waits) made_of.push_back(set);
    for (const size_t k : made_of) {
        const In& in = ins[k];
        const size_t at = code.size();
        copy(in);
        for (uint32_t w = k == set ? 1 : 2; w < in.wc; ++w) {
            if (k != set && !names_an_id(in.op, w)) continue;
            uint32_t& id = code[at + w];
            if (const auto it = again.find(id); it != again.end()) id = it->second;
            else if (id == size_id) id = whole;
        }
    }
    for (size_t k = head_at; waits && k <= set; ++k) copy(ins[k]);
    const uint32_t own = fresh(), group = fresh();
    put(code, kLoad, {t_u32, own, in_index});
    put(code, kLoad, {t_v3, group, in_group});
    const uint32_t first = op3(kIMul, t_v3, group, whole);
    put(code, kBranch, {head});
    put(code, kLabel, {head});
    const uint32_t pass = fresh(), next = fresh();
    put(code, kPhi, {t_u32, pass, zero, start, next, more});
    const uint32_t go = op3(kULessThan, t_bool, pass, n_passes);
    put(code, kLoopMerge, {end, more, 0});
    put(code, kBranchConditional, {go, body, end});
    put(code, kLabel, {body});
    const uint32_t before = op3(kIMul, t_u32, pass, n_threads), t = op3(kIAdd, t_u32, before, own);
    const uint32_t there = op3(kULessThan, t_bool, t, n_total);  // the last pass may have threads to spare
    put(code, kSelectionMerge, {done, 0});
    put(code, kBranchConditional, {there, run, done});
    put(code, kLabel, {run});
    const uint32_t x = op3(kUMod, t_u32, t, part[0]), rows = op3(kUDiv, t_u32, t, part[0]);
    const uint32_t y = op3(kUMod, t_u32, rows, part[1]), z = op3(kUDiv, t_u32, rows, part[1]);
    const uint32_t local = fresh();
    put(code, kCompositeConstruct, {t_v3, local, x, y, z});
    const uint32_t global = op3(kIAdd, t_v3, first, local);
    for (const auto& [var, mine] : instead) {
        put(code, kStore, {mine, builtin[var] == kLocalIndex ? t : builtin[var] == kLocalId ? local : global});
    }
    put(code, kFunctionCall, {t_void, fresh(), work});
    put(code, kBranch, {done});
    put(code, kLabel, {done});
    put(code, kBranch, {more});
    put(code, kLabel, {more});
    put(code, kIAdd, {t_u32, next, pass, one});
    put(code, kBranch, {head});
    put(code, kLabel, {end});
    for (size_t k = tail; k <= fn_end; ++k) copy(ins[k]);

    // --- All together: the work under its new name, the entry function in front of it
    std::vector<uint32_t> to(spv.begin(), spv.begin() + 5);
    to.reserve(spv.size() + global_code.size() + code.size() + 16);
    cur = 0;
    for (size_t k = 0; k < ins.size(); ++k) {
        const In& in = ins[k];
        if (k == first_fn) to.insert(to.end(), global_code.begin(), global_code.end());
        if (k == fn) to.insert(to.end(), code.begin(), code.end());
        if (in.op == kFunction) cur = arg(in, 1);
        const bool mine = cur == entry && k >= fn && k <= fn_end;
        if (mine && ((k >= head_at && k <= set) || (k >= tail && k < last))) continue;
        const size_t at = to.size();
        to.insert(to.end(), &spv[in.at], &spv[in.at] + in.wc);
        if (k == entry_in) {
            to.insert(to.end(), iface.begin(), iface.end());
            to[at] += static_cast<uint32_t>(iface.size()) << 16;
        }
        if (k < first_fn || (index_fn && cur == index_fn)) continue;
        if (k == fn) to[at + 2] = work;
        if (in.op == kLoad && instead.count(to[at + 3])) {
            to[at + 3] = instead[to[at + 3]];
            continue;
        }
        for (uint32_t w = 1; w < in.wc; ++w) {
            if (to[at + w] == size_id && names_an_id(in.op, w)) to[at + w] = whole;
        }
    }
    to[3] = bound;
    spv = std::move(to);
    out.threads = threads;
    out.passes = passes;
    return out;
}

}  // namespace machlator::gfx::metal
