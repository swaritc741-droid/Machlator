#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace machlator::gfx::metal {

// The byte a .metallib keeps with each function (its TYPE field).
enum class ShaderStage : uint8_t {
    Vertex = 0,
    Fragment = 1,
    Compute = 2,
    Visible = 4,
    Intersection = 6,
    Mesh = 7,
    Object = 8,
    Unknown = 255,
};

// A field of a post-tessellation vertex function's [[stage_in]], in declaration order: what
// -[MTLFunction stageInputAttributes] lists (Unity lays out its control-point buffer from the types, in this order).
struct StageInAttr {
    uint8_t location = 0;   // [[attribute(n)]]
    uint8_t data_type = 0;  // MTLDataType (Float4 6, Float3 5, ...); 0 = a type with no MTLDataType known here
    uint8_t role = 0;       // 1 = a field of patch_control_point<T>
};

struct MetallibFunction {
    std::string name;
    ShaderStage stage = ShaderStage::Unknown;
    std::array<uint8_t, 32> hash{};
    std::vector<uint8_t> bitcode;  // raw LLVM bitcode (0x0B17C0DE wrapper or BC\xc0\xde)
    std::vector<StageInAttr> stage_in_attrs;  // libraries from MSL source only (msl_library_from_source)
    // Where the bitcode lies in the parsed .metallib (parse_metallib); bitcode_size 0 = not known / not from a file.
    // A library read from a file keeps only these (parse_metallib copy_bitcode false) and the file mapped; its function
    // objects copy the bytes when the game creates them.
    uint64_t bitcode_offset = 0;
    uint64_t bitcode_size = 0;
};

struct ParsedMetallib {
    std::vector<MetallibFunction> functions;
};

// One value of an MTLFunctionConstantValues: set by index (setConstantValue:type:atIndex:) or by name (withName:).
struct FunctionConstantValue {
    uint32_t index = UINT32_MAX;  // UINT32_MAX: set by name
    std::string name;
    uint32_t type = 0;            // MTLDataType (Bool 53, Int 29, UInt 33, Float 3, Half 16, ... and their vectors)
    std::vector<uint8_t> bytes;   // the value as the game passed it
};

// A function specialised with function constant values (newFunctionWithName:constantValues:error:): the library's
// function (AIR bitcode or a packed MSL function) with the values in front of its bytes, so that everything keyed by
// the bytes (the SPIR-V disk cache, the PSO library, the logs' hash) tells the variants apart and the PSO library's
// warm-up rebuilds the same variant. Layout: "MLRFCV01", u32 value count, per value u32 index, u32 type,
// u32-length-prefixed name and bytes, then the inner function's bytes. With no values every constant is undefined
// (is_function_constant_defined() false, its value 0).
void make_specialized_function(const MetallibFunction& inner, const std::vector<FunctionConstantValue>& values,
                               MetallibFunction& out);
// Undoes make_specialized_function: false when fn is not a specialised function (values / inner untouched).
bool split_specialized_function(const MetallibFunction& fn, std::vector<FunctionConstantValue>* values,
                                MetallibFunction* inner);
// Number of components of an MTLDataType function constant type (0 = a type function constants cannot have).
uint32_t function_constant_components(uint32_t mtl_type);
// Bytes a value of that type takes in setConstantValue: (components x component size; 0 = not such a type).
uint32_t function_constant_bytes(uint32_t mtl_type);
// Component `comp` of a value: as_float / as_int hold it for float / integer types (bool: 0 / 1). False when the
// bytes are too short or the type is unknown.
bool function_constant_component(const FunctionConstantValue& v, uint32_t comp, bool& is_float, double& as_float,
                                 int64_t& as_int);
// The value meant for a function constant declared with `index` and `name`: by index first, then by name (Metal
// matches either). nullptr = undefined.
const FunctionConstantValue* find_function_constant(const std::vector<FunctionConstantValue>& values, uint32_t index,
                                                    const std::string& name);

struct BitcodeSummary {
    uint32_t block_count = 0;
    uint32_t record_count = 0;
    uint32_t function_blocks = 0;
    std::string target_triple;
    std::vector<std::string> symbol_names;
};

// Parses an Apple MTLB (.metallib) binary into individual functions and their LLVM bitcode slices.
// copy_bitcode false: each function gets only bitcode_offset / bitcode_size, its bitcode stays empty.
bool parse_metallib(const uint8_t* data, size_t size, ParsedMetallib& out, std::string& out_error,
                    bool copy_bitcode = true);

// Parses an LLVM Bitcode stream (0x0B17C0DE wrapper or raw BC\xc0\xde) and extracts
// structural summary + value symbol table names (used by AIR->SPIR-V pipeline).
bool inspect_llvm_bitcode(const uint8_t* data, size_t size, BitcodeSummary& out, std::string& out_error);

// Outcome of a single translate_air_to_spirv() call.
struct ShaderTranslateInfo {
    bool passthrough = false;  // input was already SPIR-V (synthesized/known functions)
    bool fallback = false;     // AIR lowering failed; out_spirv holds a constant-output stub
    std::string reason;        // lowering error when fallback == true
    std::string cache_path;    // SPIR-V disk cache entry that holds out_spirv ("" = it is not on disk)
    // out_spirv is no longer what the cache entry holds: RelaxedPrecision decorations were added after the entry was
    // read / stored (maybe_relax_precision). Such a module cannot be rebuilt from the entry alone.
    bool post_processed = false;
    bool cache_hit = false;  // translate_linked_vertex_to_spirv: read from the disk cache, not translated
    uint64_t spirv_hash = 0; // hash of the words in the cache entry (words_hash); 0 = there is none
    uint64_t words_key = 0;  // whose entry that is (cache_path): this function's key, or that of one with the same words
};

// FNV-1a of stage, name and bytes: the function's name in the disk cache and in the PSO library. Never 0.
uint64_t shader_function_key(const MetallibFunction& fn);
// The disk cache entry of the function `key` in this run's folder and translation variant; "" = there is no cache.
std::string shader_cache_entry(ShaderStage stage, uint64_t key);
// The entry of the function `key` holds these words (known from an earlier run, function_index.hpp): a function that
// translates to the same ones gets an entry that names that one, and they are not written again.
void note_cached_words(ShaderStage stage, uint64_t key, uint64_t spirv_hash, uint32_t words);
// A function taken from the function index: counted as the disk cache hit it was before there was one.
void note_known_function(ShaderStage stage);
// Is the function a stub in this run, because GPU faults were blamed on it (gpu_faults.txt)?
bool gpu_fault_denied(const MetallibFunction& fn);

// Reads the SPIR-V words of a disk cache entry (ShaderTranslateInfo::cache_path) back, e.g. for a shader dump of a
// function that no longer keeps them in memory. Checks the entry's magic, version and SPIR-V hash. cache_path is always the
// entry with the words in it.
bool read_cached_spirv(const std::string& path, std::vector<uint32_t>& out_spirv);

// Whether the Vulkan device has clustered subgroup operations (VK_SUBGROUP_FEATURE_CLUSTERED_BIT). Mesa Turnip
// does; Qualcomm's proprietary driver does not, and its shader compiler crashes on one (0.1.106: SIGSEGV in
// libllvm-qgl.so on OpGroupNonUniformBitwiseOr ... ClusteredReduce 32 of fs:c56b14babcab). Without them Metal's
// 32-lane SIMD-group reductions are computed with two whole-subgroup reductions (air_lower_builtins.cpp, air.simd_or
// and friends). Set once after the device is created and before the first translation; default = supported.
void set_subgroup_clustered_supported(bool supported);
bool subgroup_clustered_supported();

// Shared-memory emulation of Metal's 32-lane SIMD-group shuffles and reductions on 16-lane waves (Mali), compute
// shaders only: needs the whole workgroup to reach the operation (it uses workgroup barriers). Opt-in, MACHLATOR_SG_EMU=1.
void set_subgroup_emulation(bool on);
bool subgroup_emulation();

// MACHLATOR_ADDR_FLOOR=1 (Mali): the pointer guard also redirects addresses below 2^38 (every GPU buffer lies above it),
// so a descriptor word read as a pointer (0x1f00000000 in Cyberpunk 2077) reads zeros instead of losing the device.
void set_addr_floor(bool on);
bool addr_floor();

// Whether the driver's compiler handles OpBitcast u64 -> uvec2 correctly (the address guard splits every pointer it
// checks that way). Qualcomm's does not: for a value loaded from a push constant or from memory the low word comes
// back with its upper 16 bits cleared, so guarded addresses pointed elsewhere and the GPU faulted (DEVICE_LOST in
// the first frames, 0.1.106-0.1.119). metal_runtime's driver self-test measures it at start-up; when it is broken
// the translator splits with OpUConvert and a 32-bit shift. Like the flag above it selects a cache variant.
void set_u64_split_by_bitcast_ok(bool ok);
bool u64_split_by_bitcast_ok();
// MLR_ADDR_BEGIN
// Whether the driver's buffers lie in the upper half of the address space, at 0xffff8000'00000000 and above. AMD's do with
// RADV: desktop cards on Linux and Samsung's Xclipse. The address guard took every such address for a wild pointer, all
// reads gave zero, and the picture stayed black (issues 37 and 76). The runtime sets it at its first buffer, before any
// shader is translated. A cache variant of its own, "_h<kHighAddressForm>".
//
// The lines between the MLR_ADDR marks count in none of the translator's numbers (tools/translator_id.py), as they change
// nothing for other drivers. So: raise kHighAddressForm whenever a change between the marks changes a shader.
constexpr uint32_t kHighAddressForm = 1;
constexpr uint32_t kHighAddressWord = 0xFFFF8000u;  // the upper word of the lowest such address
void set_high_buffer_addresses(bool high);
bool high_buffer_addresses();
// MLR_ADDR_END

// Whether a subgroup broadcast may name a lane that is not running. Reading the first lane of each 32-lane half of
// the wave (air.simd_broadcast_first / simd_shuffle of ctz(ballot) in the light-list "waterfall" loops) does that
// for a half that has already left the loop; the value is unused and Turnip returns something, but Qualcomm's
// driver never finishes the dispatch. Cannot be measured at start-up (the test would lose the device), so the
// runtime sets it for every driver other than Turnip. A third cache variant.
void set_subgroup_inactive_source_unsafe(bool unsafe);
bool subgroup_inactive_source_unsafe();

// EXP bit kExpQcomUboCbuffers (0.1.272, docs/dxvk-vkd3d-review.md item 3; Qualcomm's driver only): a `constant`
// [[buffer(0..7)]] parameter whose loads sit at constant offsets below kUboWords words is read through a uniform buffer
// (set kUboSet, binding = slot, fragment slots + kUboFragmentBindingBase) instead of its device address. The runtime
// binds the buffer at its address rounded down to kUboAlign; the shader adds the rest ((address & 255) / 4 words).
// Loads with a dynamic index or a larger offset stay device-address loads. Ray tracing kernels are left alone. A cache
// variant of its own (_q16).
constexpr uint32_t kUboSet = 2;
constexpr uint32_t kUboAlign = 256;
constexpr uint32_t kUboWords = 16384;  // 64 KiB bound per slot
constexpr uint32_t kUboFragmentBindingBase = 8;
// Framebuffer fetch (Metal [[color(n)]] fragment parameters): input attachment n is set kFetchSet, binding n,
// InputAttachmentIndex n (the subpass lists every color attachment as an input attachment at its own index). Only
// pipelines of fragment shaders that read one use the fetch pipeline layout (metal_runtime_core_bindless.inl).
constexpr uint32_t kFetchSet = 3;
// Color attachments a module reads by framebuffer fetch (bit n = InputAttachmentIndex n).
uint32_t spirv_fetch_attachment_mask(const std::vector<uint32_t>& words);
void set_ubo_cbuffers(bool on);
bool ubo_cbuffers();
void set_ubo_cbuffers_dyn_only(bool on);
bool ubo_cbuffers_dyn_only();
// ARM Mali: the block is bound at the buffer's address itself, a multiple of kUboExactAlign (its descriptors allow 16), and is
// an array of uvec4. So the shader adds nothing to its offsets: a float4 is one load, a constant offset is one the compiler
// knows, and an index into an array of known length may be used. Only for a parameter whose type needs that alignment
// (air.arg_type_align_size): Metal then promises it for the address; the others are read by address as before.
// Mesa's compiler for a Mali-G720 on 72 shaders of Lies of P (2026-12-22, load/store cycles against reading by address): pixel
// shaders -49 %, compute -53 %, vertex -42 %; with the address rounded down to kUboAlign and the rest added in the shader
// (every word a load of its own) -7 / -7 / -4 %. Not measured on a phone. A cache variant of its own (_q32768).
constexpr uint32_t kUboExactAlign = 16;
void set_ubo_cbuffers_exact(bool on);
bool ubo_cbuffers_exact();
// Driver without shaderClipDistance (Mali): [[clip_distance]] is emulated with a varying at kClipEmulLocation and a
// fragment demote (air_lower.hpp). Every vertex and fragment shader changes, so a cache variant of its own (_q32).
// Must be set before the first shader is translated.
void set_clip_distance_emulated(bool on);
bool clip_distance_emulated();
// ARM Mali: the words of a vector read off a buffer root (AirLowering::emit_root_load) state the alignment the AIR load
// promises (word k: the largest power of two dividing both it and 4k) instead of 4. Mali's compilers join neighbouring
// loads into one 64 / 128-bit load only when the joined access is that aligned (Mesa bifrost_nir.c mem_vectorize_cb);
// with Aligned 4 every float4 of a constant buffer cost four load/store instructions. Turnip joins them anyway, so the
// other drivers keep the old SPIR-V. A cache variant of its own (_q256). Set before the first shader is translated.
void set_aligned_word_loads(bool on);
bool aligned_word_loads();
// Uniform constant loads gathered at the top of the entry block (air_const_hoist.cpp hoist_uniform_constant_loads). On by
// default: Turnip's preamble takes them only from there. Off for PanVK, which has no preamble: its compiler sinks UBO, SSBO
// and input loads to their uses but no load by address (Mesa 26.2.4 bifrost_nir.c, nir_opt_sink without
// nir_move_load_global), so everything gathered stayed in registers from the top of the shader and was spilled. 456
// shaders of six games, off against on, load/store cycles / spills: Mali-G720 vertex -19 % / -67 %, pixel -19 % / -43 %,
// compute -9 % / -19 %; Mali-G610 -20 % / -69 %, -17 % / -42 %, -10 % / -19 %. A cache variant of its own (_q262144). Set
// before the first shader is translated.
void set_const_hoist(bool on);
bool const_hoist();
// Counted loops end at or past their count, not only at it (air_loop_exits.hpp): a counter that a driver's compiler got wrong
// once makes one more turn instead of millions. Same results, and the test is written so that the compiler has to keep it. On
// for Arm Mali, where Resident Evil Village's light loop ran on;
// a cache variant of its own (_q1048576). Set before the first shader is translated.
void set_loop_exit_bounds(bool on);
bool loop_exit_bounds();
// The same shader written another way, for a driver whose compiler refused the usual one: constants are loaded where they are
// used, and helper pixels are kept behind each texture read by itself, so far fewer values live from one end of the shader to
// the other. For the translations this thread makes while the object lives; a cache variant of its own (_f1).
class OtherShaderForm {
public:
    OtherShaderForm();
    ~OtherShaderForm();
    OtherShaderForm(const OtherShaderForm&) = delete;
    OtherShaderForm& operator=(const OtherShaderForm&) = delete;
};
bool other_shader_form();
// Diagnostics only (no effect on the SPIR-V or the cache): the subgroup size translated fragment / compute shaders run
// at (VkContext::translated_subgroup_size; 64 on every Adreno). Below 64 (ARM Mali: 16) every translated shader
// with subgroup operations is checked against the translator's 64-lane wave / 32-lane SIMD-group model and logged
// once with what each operation does at that size ("Subgroups@16" lines). Set before the first translation.
void set_translated_wave_size(uint32_t lanes);
// A/B switches of single translator fixes (marker file machlator_translator_ab, words below; MetalDebugOptions::
// translator_ab). A set bit restores the translation before the fix; a cache variant of its own (_a<mask>), so
// switching it never mixes SPIR-V of the two translations. Set before the first shader is translated.
//   kTranslatorAbLegacyVaryings ("legacy_varyings", 0.1.96): Direct3D semantic names of Metal shader converter output
//     (normal0, tangent0, binormal0, color0/1, renderinstance0, ambient_light0, vc0, instanceid0, psize0; Control) get
//     no fixed Location: each stage numbers them from kVaryingFallbackBase in its own order, and so it does every
//     other name the table does not know (since 0.2.34 those take a Location derived from the name).
//   kTranslatorAbLegacySampleMaskIn ("legacy_sample_mask", 0.1.96): [[sample_mask]] fragment inputs (SV_Coverage,
//     Control's materialPS) read as 0 instead of BuiltIn SampleMask.
//   kTranslatorAbNoClearUav ("no_clear_uav", 0.1.96): Control's clearUavInt source is not synthesized
//     (build_clear_uav_int_spirv): its library stays empty and the clears are dropped, as up to 0.1.95. Not part of
//     the cache variant (no translated shader changes).
//   kTranslatorAbLegacyAddr64 ("legacy_addr64", 0.1.105): on drivers with the broken u64 -> uvec2 split (Qualcomm), the
//     unguarded address arithmetic widens its 32-bit offsets with OpUConvert and multiplies in 64 bits again, as up to
//     0.1.104 (AirLowering::zext_by_join). No effect where the split works (Turnip).
//   kTranslatorAbLegacyRootLoad ("legacy_root_load", 0.2.17): a multi-word load at root + dynamic word index derives
//     every word's pointer from the root with its own index (dyn + k), as up to 0.2.16. OpPtrAccessChain sign-extends
//     that index, so NIR could not see the words as constant offsets of one address: no vectorization, one 64-bit
//     add with carry per word (Palworld landscape vs:afc062497681: 29 scalar ldg). The fix chains words 1..N-1 off the
//     first word's pointer (constant offsets 4k of one address).
constexpr uint32_t kTranslatorAbLegacyVaryings = 1u;
constexpr uint32_t kTranslatorAbLegacySampleMaskIn = 2u;
constexpr uint32_t kTranslatorAbNoClearUav = 4u;
constexpr uint32_t kTranslatorAbLegacyAddr64 = 8u;
//   kTranslatorAbLegacyTexBufEntry ("legacy_tbuf_entry", 0.2.17): the texture-buffer table entry {addr, elems, meta}
//     is read as three loads, each behind the wild-address guard, as up to 0.2.16 (now one read-only 16-byte load).
constexpr uint32_t kTranslatorAbLegacyRootLoad = 16u;
constexpr uint32_t kTranslatorAbLegacyTexBufEntry = 32u;
//   kTranslatorAbOcclusionFar (0.4.49, launcher Debug "GPU occlusion culling off", no marker word): a diagnostic, not
//     a fix. In compute kernels a level sample (sample_texture_2d[_array]) of a texture whose handle the shader loads
//     from a descriptor struct named *OcclusionTexture* (Metal shader converter keeps the HLSL resource name) reads
//     3e38 in every channel: a reverse-depth / max-depth occlusion test then lets every instance through. For telling
//     whether a game's GPU culling hides objects it should draw (Death Stranding's blinking rocks and cliffs).
constexpr uint32_t kTranslatorAbOcclusionFar = 64u;
//   kTranslatorAbRowLoads (2026-12-23, launcher Debug, Runtime switches, MACHLATOR_ROW_LOADS=1; off by default): not a fix
//     taken back but a trial. A float2 / 3 / 4 at a computed address (a bone matrix's row, an instance's data) is read as
//     one vector instead of word by word, where the address is surely a whole element of 8 / 16 bytes: Turnip stopped
//     joining such words, and what Qualcomm's compiler makes of them is not known. NBA 2K26's skinning shader on the PC's
//     Turnip: 48 reads become 12. Which is faster on a phone has not been measured.
constexpr uint32_t kTranslatorAbRowLoads = 128u;
//   kTranslatorAbSingleSample (2026-12-24, MACHLATOR_MSAA=0, or a device without multisampled depth and colour): multisampled
//     textures are made with one sample a pixel, as up to 0.5.95, so a read of any sample is a read of the texel,
//     get_num_samples() is 1 and [[sample_id]] 0. Without the bit they are Vulkan's multisampled images.
constexpr uint32_t kTranslatorAbSingleSample = 256u;
//   kTranslatorAbOwnChecks (2026-12-24, MACHLATOR_FIELD_CHECKS=0): every field of a structured buffer's element is read behind
//     its own bounds check, as the shader has it, and not behind one check for the element (air_field_checks.hpp).
constexpr uint32_t kTranslatorAbOwnChecks = 512u;
//   kTranslatorAbHonestNan (2026-12-24, MACHLATOR_HONEST_NAN): the shader says that not-a-number, the infinities and the sign
//     of zero count (SignedZeroInfNanPreserve). That is Metal's MTLMathModeRelaxed / Safe; without it a driver may fold x - x
//     to 0, x * 0 to 0 and a < min(a, b) to false, whatever x is (Mesa's rules for nnan / ninf / nsz). On by itself for apps
//     packed by nxnative, whose shaders are a console's and are compiled as Relaxed; MACHLATOR_HONEST_NAN=0 turns it off, =1
//     turns it on for any game. Left out where the device does not vouch for it (float_controls_preserve).
constexpr uint32_t kTranslatorAbHonestNan = 1024u;
//   kTranslatorAbJoinedRuns (2026-12-24, launcher Debug, Runtime switches, MACHLATOR_JOINED_READS=1; off by default): a trial,
//     not a fix. In a vertex function, words of a buffer that Metal's shader converter reads one behind the other, each
//     behind a bounds check of its own, share one check for a run of up to kJoinedRunWords (air_field_checks.hpp); the
//     driver then reads a run at once. Assassin's Creed Shadows decodes its vertices so: its vertex functions on the PC's
//     Turnip, 10.8 % fewer instructions and 37.6 % fewer memory reads. A run that the buffer's end cuts reads as 0 whole.
//     Which is faster on a phone has not been measured. Nothing changes without the shader converter's checks.
constexpr uint32_t kTranslatorAbJoinedRuns = 2048u;
constexpr uint32_t kJoinedRunWords = 4;  // what one read takes; longer runs gave no more (offline, 2026-12-24)
// The five below came out of a search of 2026-12-24 over Assassin's Creed Shadows' 776 functions on the PC's Turnip (as an
// Adreno 830). The first three are on; MACHLATOR_CHECKED_ACCESS=0 (launcher Debug, Runtime switches) sets all three bits.
// The three together, that game's functions: kernels 7.5 % fewer instructions, 23.6 % fewer memory reads a thread and 29 %
// fewer estimated cycles of waiting for them (the preamble, run once a dispatch, is a third longer); fragment functions
// 1.1 % and 9.6 %; vertex functions 4.4 % and 4.3 %. A game without the shader converter's checks is translated as before:
// not one module of Dead Island 2's and Lies of P's global libraries or of Path of Exile 2's dumps differs. No phone has
// measured any of it.
//   kTranslatorAbCastEndsReads: a pointer cast between a checked word's address and its load (`bitcast i32* to float*`, every
//     float field of Metal's shader converter) keeps the word out of the form "the address stays, the value is made 0"
//     (air_field_checks.hpp words_read), as before: it gets a selected 64-bit address.
//   kTranslatorAbFullStoreTest: the converter's checked write, `select %in_range, ptr %address, ptr inttoptr (i64 1024)`,
//     gets no guard and each store through it runs the whole test of store_addr (AirLowering::select_guard), as before.
//   kTranslatorAbNoCheckedHoist: a constant-buffer read behind the converter's check of the buffer's length,
//     `select (icmp ugt i32 %bytes, K), ptr %cbuffer, ptr null`, is no uniform read for hoist_uniform_constant_loads, and
//     data loads over the budget are all left where they are, as before. Without the bit such a read goes to the top of the
//     entry block with its check: in a kernel that is ahead of the thread-in-grid branch, where the driver's preamble takes it.
constexpr uint32_t kTranslatorAbCastEndsReads = 4096u;
constexpr uint32_t kTranslatorAbFullStoreTest = 8192u;
constexpr uint32_t kTranslatorAbNoCheckedHoist = 16384u;
constexpr uint32_t kTranslatorAbCheckedAccess = kTranslatorAbCastEndsReads | kTranslatorAbFullStoreTest |
                                                kTranslatorAbNoCheckedHoist;
//   kTranslatorAbGridConstant (MACHLATOR_GRID_CONSTANT=1; a trial, off by default): every thread of every kernel asks whether
//     it lies outside the dispatch's grid (AirLowering::setup_grid_clip), although a dispatch of whole groups
//     (dispatchThreadgroups, and the one with an indirect buffer) has no grid and the runtime says so in the kernel's
//     arguments. With the bit the question stands behind a specialization constant (kGridSpecId), and such a dispatch takes a
//     pipeline with the constant 0, in which the driver drops the question and what hangs on it (compute_variant). Offline,
//     Assassin's Creed Shadows' 634 kernels with the constant 0: 4.4 % fewer instructions. A trial because that pipeline
//     is one more variant of the kernel: nothing builds it ahead of the kernel's first dispatch yet (the PSO library and the
//     kernels built before a game starts know the variant with the question), so the first dispatch of each kernel waits
//     for the driver, and a kernel dispatched both ways is compiled twice.
constexpr uint32_t kTranslatorAbGridConstant = 32768u;
// SpecId of "threads of this dispatch may lie outside its grid" in a kernel (0..2 are the threadgroup's size). Its default
// is 1, so a pipeline made without it is the kernel as it always was.
constexpr uint32_t kGridSpecId = 3;
//   kTranslatorAbEndSwapWrites (MACHLATOR_HELPER_END_SWAP=1; a trial, off by default): where helper pixels are kept through
//     texture reads (Turnip on Adreno 8xx, keep_helpers_through_reads), a fragment function that writes an image gets the one
//     swap at its end and one in the write, not a swap behind each of its reads, when it has three reads or more. Offline, 12
//     of Assassin's Creed Shadows' 106 fragment functions change (terrain), and all 106 together have 4.4 % fewer
//     instructions and a quarter fewer texture instructions. It changes the guard that stops a GPU fault on Adreno 8xx, so a
//     phone has to say that the fault stays away.
constexpr uint32_t kTranslatorAbEndSwapWrites = 65536u;
constexpr uint32_t kTranslatorAbCacheBits = kTranslatorAbLegacyVaryings | kTranslatorAbLegacySampleMaskIn |
                                            kTranslatorAbLegacyAddr64 | kTranslatorAbLegacyRootLoad |
                                            kTranslatorAbLegacyTexBufEntry | kTranslatorAbOcclusionFar |
                                            kTranslatorAbRowLoads | kTranslatorAbSingleSample |
                                            kTranslatorAbOwnChecks |
                                            kTranslatorAbHonestNan | kTranslatorAbJoinedRuns |
                                            kTranslatorAbCheckedAccess | kTranslatorAbGridConstant |
                                            kTranslatorAbEndSwapWrites;
void set_translator_ab(uint32_t mask);
uint32_t translator_ab();
// The float widths (bits 16 and 32) for which the device keeps NaN, the infinities and the sign of zero when a shader asks
// (VkPhysicalDeviceVulkan12Properties shaderSignedZeroInfNanPreserveFloat16 / 32). 0 = none. Set before the first shader.
void set_float_controls_preserve(uint32_t widths);
uint32_t float_controls_preserve();
// Native texel-buffer views (default on): a texture buffer whose format the device can read as a uniform texel buffer
// gets a VkBufferView in bindless binding kTexelBufferBinding at its slot, and its table entry carries kTexBufViewFlag;
// reads of such buffers are OpImageFetch (air_lower_textures.cpp tb_fetch_fn). Off when the device lacks update-after-
// bind / dynamic indexing for uniform texel buffers: a cache variant of its own (_q64). Set before the first shader.
constexpr uint32_t kTexelBufferBinding = 8;
// Texture buffers have slots of their own (2026-12-20): gpuResourceID = texture base + kTexBufHandleBit + slot, the images'
// = texture base + slot. Unreal makes one texture per typed view of a buffer: ~120000 live ones in Dead Island 2's
// world next to ~11000 images, and with one numbering for both the 65536 slots ran out, so everything made after that
// read as empty. The texture-buffer tables (TexBufEntry, bindings kTexelBufferBinding and kStorageTexelBufferBinding)
// have texture_buffer_slots() entries: kMaxTexBufSlots, or kSmallTexBufSlots on a device whose descriptor limits hold no
// more (a cache variant of its own, _q4096). A power of two: shaders mask with it. Slot 0 is never given out (a nil
// texture binding), nor is the last one (where a nil handle in an argument buffer lands). Set before the first shader.
constexpr uint32_t kTexBufHandleBit = 0x40000u;
constexpr uint32_t kMaxTexBufSlots = 0x40000u;
constexpr uint32_t kSmallTexBufSlots = 0x10000u;
void set_texture_buffer_slots(uint32_t slots);
uint32_t texture_buffer_slots();
// Whether a read through a uniform texel buffer view compares the element with the table's count itself. A view spans
// exactly that many elements (register_texture_buffer) and an empty slot has the fallback view (zeros), so the check
// repeats the hardware's where the driver vouches for that: Turnip offers robustBufferAccess2 (a texel read past the
// view gives zeros) and builds the same code and descriptors with or without it. There the check is left out: it took
// 22 % of the instructions of Dead Island 2's vertex shaders, which fetch each vertex stream that way (2026-12-20).
// Every other driver keeps it, as does MACHLATOR_TEXBUF_CHECK=1 (launcher Debug, Runtime switches). A cache variant of
// its own (_q8192). Set before the first shader.
void set_texel_read_check(bool on);
bool texel_read_check();
// Helper invocations kept alive through every texel read of a fragment shader (Turnip on Adreno 8xx, 2026-12-21).
// ir3 ends helper invocations ((eq)) after the last instruction that needs them, and a read with an explicit LOD or a
// fetch does not: stock Turnip then runs the last bindless (s2en) reads of Resident Evil Village's PS_Forward with the
// helpers gone, and the GPU faults on addresses that are pixel data. BioSensor MK-V's tex_s2en_helpers_quirk keeps them
// until after the last s2en read (its dump: (eq) right after it; with the quirk off the game crashes there too).
// spirv_helpers.hpp does the same from the shader: every read feeds one quad swap in the last block, an identity that ir3
// counts as a use of helpers. (0.5.43 used OpGroupNonUniformQuadBroadcast from SubgroupLocalInvocationId & 3: no crash, but
// pixels took their quad neighbours' texels, so that index is not the hardware quad position on Adreno 8xx; a swap needs no
// index. Up to 0.5.93 two swaps behind every read: dearer, and undefined where the neighbour is not in the same branch.)
// MACHLATOR_TURNIP_HELPER_TEX=0 (launcher Debug, Runtime switches, on by default) leaves it out. Cache variant _q65536.
void set_helper_texel_reads(bool on);
bool helper_texel_reads();
// Texture-buffer kinds of the signed 8- / 16-bit formats (metal_runtime texture_buffer_layout): stored as their unsigned
// twins (kinds 4, 6, 8), sign-extended when read.
constexpr uint32_t kTexBufKindR8Sint = 23, kTexBufKindRGBA8Sint = 24, kTexBufKindR16Sint = 25;
constexpr uint32_t kTexBufViewFlag = 0x10000u;  // TexBufEntry meta bit: the slot has a native view
void set_texel_buffer_views(bool on);
bool texel_buffer_views();
// How far those views go (2026-12-14), set once from what the device can do (metal_runtime_core_bindless.inl):
//   texel_views_complete(): every texture-buffer format has a view and the runtime gives each texture buffer one, so a
//     read is the fetch alone. Without it each read also carries the decode of 25 formats from the device address,
//     which the driver inlines at every read: 10-15 ms of compile time per read on the phone's Turnip (a Palworld
//     vertex shader with 48 reads took 0.8 s instead of 0.05 s), for a branch no run has ever taken.
//   texel_buffer_writes(): writes, and reads of an access::read_write texture, go through storage texel buffers
//     (binding kStorageTexelBufferBinding, the same slots): the hardware packs the format, and a byte or half-word
//     element takes one store instead of two atomics. Off: device addresses, as before.
// Cache variants of their own (_q512 = reads not complete, _q1024 = writes through addresses), also as marker
// machlator_shader_quirks for an A/B.
constexpr uint32_t kStorageTexelBufferBinding = 10;
void set_texel_buffer_level(bool views_complete, bool storage_writes);
bool texel_views_complete();
bool texel_buffer_writes();
// Read-only buffers through the texture cache (0.1.58, marker machlator_rbuf_views; needs texel_buffer_views()): every
// MTLBuffer bound to a render stage gets an RGBA32_UINT uniform texel buffer view of its whole VkBuffer, in bindless
// binding kRbufBinding at a slot of its own. The encoder passes a view word per [[buffer(n)]]: slot | (byte offset / 16)
// << 16, 0 = no view (setBytes, offset not 16-aligned or >= 1 MiB). Push-constant members kPcFirstInlineView.. hold
// those of buffers 0..7 (vertex, then fragment), StageArgs + kStageArgsViewOffset all 32. A vertex or fragment shader
// that writes no device memory reads the dynamically indexed words of its buffer parameters through the view
// (OpImageFetch: the texture cache instead of global loads) when the words sit in one 16-byte element, and through the
// device address otherwise. A cache variant of its own (_q128). Set before the first shader.
constexpr uint32_t kRbufBinding = 9;
constexpr uint32_t kMaxRbufViews = 65536;  // slot 0 = no view
void set_rbuf_views(bool on);
bool rbuf_views();
// 64-bit texture atomics (2026-12-15): Metal's atomic_max / atomic_min on a ulong texture (an RG32Uint texture with
// ShaderWrite / ShaderAtomic usage: UE5's Nanite visibility buffer, MicropolyRasterize / HWRasterizePS) go to an
// R64_UINT view of it in bindless binding kR64Binding, the texture slots (R64ui storage images, OpAtomicUMax / UMin
// on OpImageTexelPointer, SPV_EXT_shader_image_int64). On when the device has VK_EXT_shader_image_atomic_int64 and
// room for the binding; off: such shaders fail the translation (stubs, as up to 0.4.7), a cache variant of its own
// (_q2048). Set before the first shader.
constexpr uint32_t kR64Binding = 11;
void set_image_atomic64(bool on);
// Fragment [[barycentric_coord]] needs VK_KHR_fragment_shader_barycentric; off: it reads as the triangle's middle, a cache
// variant of its own (_q262144). Set before the first shader.
void set_fragment_barycentric(bool on);
bool fragment_barycentric();
bool image_atomic64();
// 64-bit atomics on buffers (2026-12-23): Metal's atomic_max / atomic_min of a device atomic_ulong. On when the device has
// shaderBufferInt64Atomics; off: shaders with them fail the translation, a cache variant of its own (_q131072). Set
// before the first shader.
void set_buffer_atomic64(bool on);
bool buffer_atomic64();
// Translations since start that read buffers through views: shaders eligible (vertex / fragment without device
// writes), shaders with at least one such load, and the loads.
void note_rbuf_translation(uint32_t loads);
void rbuf_translation_stats(uint64_t& eligible, uint64_t& shaders, uint64_t& loads);
// The translation variant of this run as a file-name suffix ("_q<mask>_e<mask>", empty for the plain one), final once
// the bindless setup has run: the disk cache name of every shader carries it, and so do the pipeline cache file and
// its PSO warm-up list (key_pipeline_cache_by_driver). Until 0.1.59 both were shared: with machlator_rbuf_views the
// warm-up found every pipeline "already in the cache" (it was, for the plain shaders), and the game compiled the _q128
// ones in the background all session, ~200-400 ms each, ~45 ms of CPU per frame (log 165212).
std::string shader_variant_suffix();
// The kUboSet bindings a module declares (bit b = binding b).
uint32_t spirv_ubo_binding_mask(const std::vector<uint32_t>& words);

// Developer environment switches that change the translator's output, read once: 1 = MLR_NO_CONST_HOIST (no
// constant-load hoisting). Bit 2 was MLR_NO_CFG_STRUCT until 0.1.231: the CFG structurizer is now the only path
// for control flow the block order cannot express. A nonzero mask selects its own disk cache variant ("_e<mask>"),
// so a run with a switch neither reads nor overwrites the SPIR-V of a run without it.
uint32_t translator_env_switches();

// Translates an AIR function (or raw SPIR-V passthrough if magic == 0x07230203) into SPIR-V words.
// When lowering fails, a minimal stub module is produced (vertex: degenerate position,
// fragment: magenta, compute: empty) and the call still returns true; out_info->fallback reports it.
bool translate_air_to_spirv(
    const MetallibFunction& fn,
    std::vector<uint32_t>& out_spirv,
    std::string& out_error,
    ShaderTranslateInfo* out_info = nullptr);

// A vertex function translated together with the functions its pipeline links (Metal Shader Converter stage-in
// functions, air_module.hpp stage_in_link). No stub: false with the reason when it does not translate. The disk cache
// keeps the result under a key of all the functions together.
bool translate_linked_vertex_to_spirv(
    const MetallibFunction& fn,
    const std::vector<const MetallibFunction*>& linked,
    std::vector<uint32_t>& out_spirv,
    std::string& out_error,
    ShaderTranslateInfo* out_info = nullptr);

// Version of everything that is persisted between runs: translated SPIR-V modules and the
// VkPipelineCache. BUMP THIS whenever the translator (air_*.cpp) / the bindless layout / StageArgs / pipeline
// state translation changes: the cache then lives in a new <root>/v<N>/ folder and older
// version folders are deleted at startup, so every shader and pipeline is rebuilt once.
// v6: unguarded StageArgs loads, 32-bit bindless slot math.
// v7: compute shaders with barriers keep out-of-grid threads alive (writes sunk) instead of returning early.
// v8: flattened-CFG barrier scheduling parks only at barrier blocks (v7 serialized divergent paths: 70-700 ms
//     dispatches). The GPU-fault list is carried over from the previous version.
// v9: simdgroup_barrier -> OpMemoryBarrier (it sits in divergent loops); simdgroup barriers no longer park.
// v10: pointer guard also redirects wild addresses (>= 1 TiB, e.g. 0x492492490000) into the null buffer.
// v11: structured CFG lowering (air_cfg_struct.cpp) replaces the flattened dispatch loop for every reducible CFG
//      (450 of 937 corpus shaders were flattened).
// v12: bitcode forward references (pushValueAndType type field) parsed; 4 compute shaders that fell back to
//      stubs translate now (light-list builders among them).
// v13: no translator change; bumped to drop the v12 GPU-fault list (see kGpuFaultCarryFromVersion).
// v14: compute built-in parameters other than thread/threadgroup position (thread_index_in_threadgroup,
//      thread_index_in_simdgroup, simdgroup_index_in_threadgroup, threads_per_*) were dropped by the metadata
//      parser and read as 0 in 309+ corpus shaders.
// v15: vertex stage-in ([[attribute(n)]], air.vertex_input) becomes Location inputs fed by MTLVertexDescriptor
//      vertex buffers, and air.front_facing reads gl_FrontFacing; both read as 0 before (2411 warnings in the
//      0.1.14 log: geometry collapsed to the origin, the black screen after the intro).
// v16: CST_CODE_DATA constants (ConstantDataVector/Array such as `<4 x i32> <i32 0, i32 1, i32 1, i32 0>` or
//      `<4 x float> <...>`) were materialized as zero. cs:3dfe's light-list counter reset wrote (0,0,0) instead of
//      (0,1,1) indirect args, so the froxel light lists were never consumed and cs:9e8b overran them.
// v17: bindless texture table 8192 -> 65536 slots (slot mask in every shader); 0.1.37 overflowed it in the open world.
// v18: CONSTANTS_BLOCK_ID ConstantExprs (CE_GEP/CE_INBOUNDS_GEP/CE_CAST/CE_BINOP + poison undef) and GLSL.std.450
//      SMin/UMin/SMax/UMax opcode swap; fixes cs:aa95aea3ad5d prefixSum2[0] uninit + UMax(~4e9) instanceCount.
// v19: Clamp dynamic Function/Private/Workgroup array/vector OpAccessChain indices to [0, count-1]; fixes
//      speculative -1 PVTMEM indexing in cs:53f4e96f7f11 CalcSurfelShadow (and cs:aa95, cs:8bb1).
// v20: sample_compare_depth_2d* reads a Depth=1 image from bindless binding 6 (depth-compare views, D32 fallback)
//      through a compareEnable sampler from binding 7, with Grad (0,0) instead of Lod 0 (cs:53f4e96f7f11 SMMU
//      read-invalid faults); the structurizer moves loop exits out of the loop body (cs:a5598497d616 barriers
//      + return ended up inside a loop: 30 s ir3 hang). Bindless set layout grew to 8 bindings.
// v21: air.simd_{or,and,xor,min,max,sum} in vertex functions lower as a one-lane SIMD-group (the value itself)
//      instead of failing translation (vs:087fa3ce9f79 / vs:6b4f3350ece4 ran as stubs: missing meshes).
// v22: phi/select of pointers into different local arrays lower to a candidate index + shared indices,
//      expanded per root at each load/store (fs:6da953332021 emitted `OpPhi %ulong` of Function pointers:
//      invalid SPIR-V that segfaulted Turnip's compiler and read garbage via the device-address path).
// v23: guard BDA base pointers once at pointer load / dynamic GEP and share the guarded base across
//      constant-offset GEPs (<= 256 KiB), folding consecutive GEP constant offsets so Mesa Turnip can
//      vectorize contiguous scalar loads into 128-bit ldgb.4 instructions.
// v24: the BDA pointer guard works on the 32-bit halves of the address (no 64-bit sub/compare/add/select);
//      needs the runtime's 1 MiB-aligned null buffer.
// v25-v27: root-relative loads (OpPtrAccessChain on the guarded root), a 32-bit GEP experiment and its revert.
// v28: dynamic GEPs off a guarded root add a masked u32 word index (root mask: ~0 or 64 KiB in the null buffer)
//      instead of a 64-bit add + a second full guard; loads index the root with it (ldg base + register offset).
// v29: dual-source blending ([[color(0), index(1)]] -> Location 0 Index 1); dynamic GEP words taken as unsigned
//      only for provably non-negative indices (others: sign-extended 64-bit add); stores/atomics through a
//      redirected (nil / wild) pointer go to the write sink instead of the null buffer's zero region.
// v30: uniform constant-buffer loads (constant offset from a uniform `constant` root) hoisted into the entry block,
//      so Turnip's preamble keeps them in the constant file instead of per-fiber registers.
// v31: air.sample_texture_* honour level(x) / bias(x) (implicit LOD in fragment shaders), gradient(dPdx, dPdy) and
//      constant texel offsets; every sample used to read mip 0 with the offset dropped.
// v32: Metal SIMD-groups modelled as 32-lane clusters of the 64-wide wave (ballot/shuffle/reduce/first-lane),
//      simd_is_helper_thread and irconverter_discard via demote-to-helper; varyings linked by [[user(name)]]
//      instead of position, integer varyings flat and bit-exact, [[flat]]/[[centroid]]/[[no_perspective]]
//      honoured, [[clip_distance]] -> BuiltIn ClipDistance.
// v33: SIMD reads whose source lane is uniform per 32-lane cluster (broadcast_first, read-first-lane shuffles,
//      constant-lane shuffles) use two wave-uniform OpGroupNonUniformBroadcast + select, shuffle_up/down use relative
//      shuffles: v32's absolute shuffles with a per-cluster index became read-invocation loops in Turnip (cs:9e8b
//      3 -> 31-40 ms).
// v34: simd_broadcast_first heading a waterfall loop (compare with its own argument, non-matching lanes retry with
//      unchanged state) uses the wave-wide OpGroupNonUniformBroadcastFirst again: the per-SIMD-group select made
//      the loop body divergent (cs:9e8b 32 -> 48 regs, spills, 15.8 ms per frame in 0.1.78).
// v35: structured CFG lowers the join of a plain if/else as its OpSelectionMerge instead of a single-iteration
//      loop (cfg::PlanItem::sel); the 32-bit word of a simd_ballot is picked with two extracts + select instead
//      of OpVectorExtractDynamic.
// v36: loads from `constant` memory go through a PhysicalStorageBuffer Block whose member is NonWritable, so Turnip
//      may reorder them and move them into the preamble even in shaders that write buffers / images. The v34 note
//      was wrong about cs:9e8b: its 48 registers and spills date from v30 (0.1.75), whose hoisted constant loads
//      could not reach the preamble of a writing compute shader and stayed live from its top.
// v37: uniform constant-load chains (argument-buffer pointer chasing) are moved to the top of the entry block in
//      load-level order (hoist_uniform_constant_loads), so the per-draw preamble issues every addressable load per
//      memory round: fs:ebb0b26502a1 has 3 load levels but its preamble waited 12 rounds.
// v38: [[buffer(0..7)]] addresses come from push constants (kPcInlineBufs below) instead of the StageArgs table:
//      the first preamble round (table -> argument buffer address) is gone; IR3 of 0.1.92 still showed FS 7 / VS 6
//      memory rounds, the first being that table load.
// v39: [[early_fragment_tests]] (a string after the inputs node of !air.fragment) -> OpExecutionMode
//      EarlyFragmentTests. It was ignored: fragment functions that write buffers / textures ran, and wrote, for
//      fragments the depth / stencil test rejects, and ones that discard wrote depth only for kept fragments.
// v40: read_write UAV textures (access::read_write == 3 or read+written/fenced/atomically modified in the same
//      shader) read through binding 2/5 via OpImageRead (StorageImageReadWithoutFormat, Coherent) instead of
//      OpImageFetch on binding 0 (Adreno TP L1 sampled-image cache is not coherent with storage writes in one
//      dispatch, breaking FSR SPD luminance pyramid / RMW passes); air.fence_texture orders Device scope.
// v41: the compute grid clip (return for threads outside a dispatchThreads grid / extra workgroups) is placed after
//      the uniform constant-load chains at the top of the entry block instead of before them: behind the return the
//      chains were non-uniform control flow, so Turnip's preamble could not take them and every wave of a compute
//      shader chased its argument-buffer pointers and guarded them (IR3: 3-19 guards and 11-66 ldg per hot CS).
// v42: the same for compute shaders whose structured plan opens a loop-once wrapper (non-selection BlockBegin) before
//      the entry block's code: v41 stopped at that plan item and kept the clip on top (145 of 825 corpus CS, among
//      them the hot cs:2fc5a7958747 / cs:65a277fea359 of log 194215); the chain run now moves in front of it.
// v43: decorate the OpAccessChain, OpLoad, and OpSampledImage results of bindless texture/sampler accesses with
//      NonUniform (in addition to the slot index tid32/sid32), as required by SPV_EXT_descriptor_indexing and Mesa
//      Turnip's vtn_handle_texture (which checks SpvDecorationNonUniform on the loaded image/sampler/OpSampledImage
//      rather than the OpAccessChain index; without it Turnip left texture_non_uniform=0 and emitted .uniform samgq
//      for per-layer textures inside the 32-lane ClusteredReduce 32 multilayer G-buffer loop of fs:9f78cd2f40f3,
//      fs:51a44a809b0e, and fs:8b3c157a5d12, causing flickering 8x4/4x2 fragment rectangles across tile borders).
// v44: correctness round of the translator audit (docs/runtime-audit.md, phase 1):
//      * aggregate layout per the AIR DataLayout (arrays aligned like their element, structs like their most aligned
//        field): every ray generation kernel read IRDispatchRaysArgument past the miss table (hit group table,
//        dispatch size, resource heaps) at wrong offsets; no vertex / fragment / plain compute GEP changes
//        (tests/test_shaders/gep_layout_diff.cpp);
//      * LOAD / STORE carry the alignment the AIR record states instead of min(16, size);
//      * fcmp false / ord / uno / true, icmp eq / ne on i1, every i1 binary operator, trunc to i1 = bit 0 (also for
//        vectors), zext / sext of <N x i1> lane-wise; unknown predicates / operators fail the translation;
//      * unknown value-defining function records and unknown metadata records fail the translation (they shifted
//        value / metadata ids silently); DISTINCT_NODE is metadata code 5 (12 is GENERIC_DEBUG), and every
//        id-defining metadata record keeps a placeholder;
//      * pointer arithmetic on local pointers (a nonzero / dynamic first GEP index) is added to the base's array
//        index (clamped) or fails, instead of becoming a further access-chain index;
//      * sample_compare with an offset / bias / level above 0 / min_lod, a min_lod_clamp on any sample, a texture
//        write to a mip level above 0 fail instead of being ignored; [[position, invariant]] -> Invariant, other
//        unknown output attributes are logged.
// v45: the flattened-CFG ("dispatch loop") path and its workgroup barrier scheduler are gone (docs/runtime-audit.md,
//      S16): no shader of the game's two caches took it since the structurizer (v11). Compute shaders with
//      threadgroup barriers lose the unused Workgroup uint[3] it declared (319 of 825 corpus CS, 13 words each);
//      every other module is byte-identical to v44.
// v46: GPU round of the runtime audit (docs/runtime-audit.md, phase 4, measured with tools/qgl_probe/shader_stats.py):
//      * S11: sample_compare samples with an explicit Lod 0 instead of Grad (0,0),(0,0) (Turnip: same code; Qualcomm:
//        -0.2..-0.4 % instructions).
//      * S12: a store / atomic through a pointer the read path already guarded reuses that guarded root and its
//        mask (store_addr_of) instead of guarding the address again (Turnip: CS -4 %, the 254 changed FS -32 %
//        instructions; Qualcomm: -1 % / -5.7 %).
//      * S14: a merge construct whose body ends in one Switch, or is one loop left to the merge, is lowered without
//        the single-iteration loop around it, like the plain if/else join since v35 (PlanItem::sel).
// v47: Lies of P (natively compiled UE4 MSL): precise air.* math next to fast_*, llvm.* math (llvm.fmuladd),
//      air.convert.s/u (and integer sources of air.convert.f), air.any / air.all, a plain air.discard_fragment;
//      the shaders that fell back on them before now translate (cached fallbacks of v46 are not reused).
// v48: bool (i1) sources of air.convert.* lower to OpSelect: v47 emitted OpConvertUToF on an i1, which failed NIR
//      validation and crashed Turnip's compiler (0.1.27, "u2f32 ... invalid src bit size: 1").
// v49: texture calls whose AIR result is a plain vector (not the converter's struct) give it the AIR element type
//      (int texels bitcast, half converted): v48 left a float vec4 that integer uses then read (invalid SPIR-V).
// v50: zext / sext / uitofp / sitofp of <N x i1> vectors select lane-wise constants (were OpUConvert on a bool
//      vector: "u2u8 ... invalid src bit size: 1" in Turnip, 0.1.29).
// v51: min_lod_clamp of a sample is ignored (logged) instead of failing the shader (148 Lies of P fragment shaders);
//      llvm.memset zero-initialises a whole local variable (or a tiling prefix of a local array).
// v52: <4 x T> loads from / stores into a 3-lane vector local (float3 / int3 take 16 bytes in AIR) go through the
//      3 lanes (154 Lies of P vertex shaders failed with "Mismatched local load type").
// v53: UE4 varyings [[user(locnN)]] get Location N in both stages (were numbered per stage in declaration order,
//      so vertex outputs and fragment inputs did not match).
// v54: air.gather_texture_2d (non-array), air.sample_compare_depth_cube / air.sample_depth_cube (shadow cube maps),
//      llvm.memcpy between local variables; sample_texture_3d_grad no longer reads dPdy as the offset.
// v55: texture-buffer kinds 10..18 (RGBA8Snorm, RG32/RGBA32 raw, RG/RGBA16 Float/Snorm/Unorm): UE4 vertex
//      factories fetch tangents / UVs through them; they read 0 before (flat, unlit 3D geometry).
// v56: texture-buffer kinds 19..22 (RGBA16 / RG16 Uint / Sint); [[base_vertex]] / [[base_instance]] read BuiltIn
//      BaseVertex / BaseInstance (DrawParameters) instead of 0.
// v57: air.base_vertex / air.base_instance were decoded as unknown semantics (v56 never materialized them);
//      [[render_target_array_index]] / [[viewport_array_index]] -> BuiltIn Layer / ViewportIndex (vertex output,
//      fragment input) for layered render passes.
// v58: block-order CFG checks selection nesting (an inner header merging past the outer merge goes to the
//      structurizer); the 24 Chunk2 / 4 Chunk0 fragment shaders with `a && b` short-circuits now validate.
// v59: llvm.memcpy device -> device, air.read_texture_1d, air.read_texture_2d_ms (sample = the texel: textures are
//      single-sampled), air.get_num_samples_texture_2d_ms (1), air.is_function_constant_defined (false).
// v60: texture-buffer reads / writes call tb_read_fn / tb_write_fn: R32 kinds branch past the all-format decode
//      (and write with one store instead of two atomics). Niagara cs:8422 177k -> see corpus.
// v61: texture-buffer reads with a native view (TexBufEntry flag kTexBufViewFlag) are OpImageFetch on the bindless
//      uniform texel buffer table (set 0, binding kTexelBufferBinding): texture cache and hardware format decode
//      instead of a device-address load and the decode switch (UE4 vertex factories: tangents / UVs per vertex).
// v62: the fallback element address of a native-view read (base + coord * bpp, 64-bit) is computed inside
//      tb_fetch_fn's device-address branch: the Turnip compiler kept it in the native path (vs:bd2ef819df8c).
// v63: post-tessellation vertex functions ([[patch(triangle, 3)]], 211 in LiesofP_Chunk0 SM5.3) become
//      TessellationEvaluation modules instead of stubs; memcpy between locals of different types copies scalar by
//      scalar (201 hull kernels: a whole FBasePassVSToDS into threadgroup FFlatTessellationHSToDS).
// v64 (0.1.74): select of aggregates lowered per member (0.1.72; a {[1 x ptr]} select was OpSelect of a struct type
//      with 64-bit address operands: invalid SPIR-V that crashes Turnip's compiler, Palworld cs:896f59a7ca89 at
//      character creation - the phone kept the v63 module from before the fix), air.clz vectors, air.extract_bits,
//      air.simd_prefix_exclusive_sum, spvFindUMSB/SMSB. Every game's cache is translated again once.
// v65: pull-model interpolation (interpolant<T, P> parameters read by air.interpolate_{center,centroid,sample,offset}_
//      {perspective,no_perspective}): Control's material pixel shaders (Metal Shader Converter) all fell back,
//      "Unsupported call air.interpolate_sample_perspective.v2f32", and drew nothing into the G-buffer.
// v66 (audit of 2026-12-10): integer 1D / 3D / cube textures read through integer views, signed textures written through
//      signed ones, signed 8- / 16-bit texture buffers; NaN rules of fmin / fmax / clamp / saturate, precise pow of a
//      negative base, rint; constant-expression operators; popcount / reverse_bits of 8 / 16 / 64-bit values; negative
//      32-bit GEP indices; threads_per_grid of dispatchThreads; threads outside the grid no longer write threadgroup
//      memory; fragment [[primitive_id]]; [[point_size]]; 16-bit [[vertex_id]] / [[instance_id]].
// Texture buffers through views only (2026-12-14, texel_views_complete): no bump, the translator id empties the modules
//      and keeps the compiled pipelines of the shaders that did not change.
// v67 (2026-12-13): a kernel's [[stage_in]] reads 8- and 16-bit attribute formats (normalized, integer, half): Unity's
//      hull kernels fetch the mesh's own vertex streams.
// v68 (2026-12-16, Baldur's Gate 3): the module's own functions are inlined, float to bool conversions are comparisons,
//      arrays of textures as parameters, [[texture(64..127)]], varyings without [[user()]] linked by name.
// v69 (2026-12-17, No Man's Sky): air.fmin3 / air.fmax3 (their .f16 and .v4f16 forms: the game's stageMain fragment
//      shaders failed to translate and drew nothing, a black screen) and a wider value stored into a 16-bit local.
//      (2026-12-17, No Man's Sky, still v69): a global's initializer wrapped in one-member aggregates (SPIRV-Cross's
//      constant arrays: "aggregate of 1, type kind 7"), a static initializer's whole-global copies and its stores/
//      loads through pointers it does not resolve, [[front_facing]] of any declared type, and no warning for a global
//      the body never names.
//      (2026-12-17, No Man's Sky, still v69): unknown varying names take the full 0..30 Location pool (linear probing
//      on collision) when a stage has no known varying names: 0 duplicate Locations and 0 VS/FS mismatches over NMS's
//      285 vertex/fragment pairs.
// v70 (2026-12-18, performance, PR #73): rotate entry-block uniform constant-load chains ahead of leading structured-CFG
//      BlockBegin wrappers on all stages (not only compute shaders with a grid clip), and promote read-only local
//      allocas copied from constant-buffer parameters directly to those parameters (promote_const_buffer_allocas),
//      their dynamic array indices still clamped to the array.
// v71 (2026-12-19, PR #127, SDL 2's built-in Metal shaders): a metallib without MDSZ takes each module's size from its
//      bitcode wrapper, and LLVM 3.x's records are decoded: INBOUNDS_GEP_OLD, LOAD and ALLOCA without their type, and
//      METADATA_OLD_NODE (the air.* argument descriptions). Those shaders failed or lost their stage inputs (cached).
//      An alloca of type id 0 keeps that type (it took its size operand's), which changes a few modern shaders.
// v72 (2026-12-20, PR #118, Len's Island / general): prove non-negative <=32-bit scalar allocas in is_nonneg() so MSL
//      loop counters keep 32-bit unsigned dynamic constant-buffer offsets (ldg.a.u32, no 64-bit carry ops), and fold
//      (x * C) / C -> x for Unity HLSLcc instanced shaders.
//      Selective loop-UBO mode on Turnip uses its own cache variant bit (16384 in _q<mask>).
constexpr uint32_t kShaderCacheVersion = 73;

// Compute [[stage_in]] (a kernel fetching through the MTLStageInputOutputDescriptor of its pipeline: UE4's and
// Unity's hull kernels). The descriptor is pipeline state: specialization constants SpecId kStageInSpecBase +
// location * 4 + k:
//   k = 0: format (bits 0..2 component count, 0 = attribute not described; bits 4..7 the encoding: 0 float, 1 uint,
//          2 sint (32-bit); 3 unorm, 4 snorm, 5 uint, 6 sint (8-bit); 7 unorm, 8 snorm, 9 uint, 10 sint, 11 half (16-bit)),
//   k = 1: byte offset, k = 2: buffer index | step function << 8 | step rate << 16, k = 3: stride;
// SpecId kStageInIndexSpec: index buffer index | (MTLIndexType + 1) << 8 (0 = none). Locations 0..15.
constexpr uint32_t kStageInSpecBase = 64;
// A kernel's `threadgroup T* p [[threadgroup(n)]]`: SpecId kThreadgroupSpecBase + n is the length of its memory in 32-bit
// words, as the encoder gives it (-setThreadgroupMemoryLength:atIndex:); kThreadgroupArgWords without one.
constexpr uint32_t kThreadgroupSpecBase = 40;
constexpr uint32_t kThreadgroupArgs = 16;
constexpr uint32_t kThreadgroupArgWords = 4;
constexpr uint32_t kMaxThreadgroupBytes = 32768;
constexpr uint32_t kStageInLocations = 16;
constexpr uint32_t kStageInIndexSpec = kStageInSpecBase + kStageInLocations * 4;
constexpr uint32_t kStageInSpecWords = kStageInLocations * 4 + 1;
// MLR_STAGE_IN_BEGIN
// Two more fields of the format (2026-12-27, Sniper Elite 4): bit 8, the attribute may begin inside a word (its offset or its
// stride is not a multiple of 4); bits 9..10, what an 8-bit unorm word really holds: 1 = 10-10-10-2 unorm, 2 = 10-10-10-2
// snorm, 3 = the bytes of BGRA. A shader of before reads them as 0.
constexpr uint32_t kStageInAcross = 1u << 8;
constexpr uint32_t kStageInPackedShift = 9;
// The lines between the MLR_STAGE_IN marks count in none of the translator's numbers (tools/translator_id.py), as they act on
// kernels with [[stage_in]] only. So: raise this one, which is in the cache keys of those, whenever a change between the marks
// changes a shader.
constexpr uint32_t kStageInForm = 1;
// MLR_STAGE_IN_END
// MLR_MESH_BEGIN

// Mesh and object functions (air_lower_mesh.cpp). [[threadgroup(n)]] parameters: n below kMeshThreadgroupSlots, the length
// (-setObjectThreadgroupMemoryLength:atIndex:) in 32-bit words is the specialization constant kMeshThreadgroupSpecBase + n.
constexpr uint32_t kMeshThreadgroupSpecBase = 40;
constexpr uint32_t kMeshThreadgroupSlots = 16;
// A function constant the runtime adds (make_specialized_function) for draws whose grid of threads is no multiple of the
// threadgroup: threads outside the grid (StageArgs, as for dispatchThreads) then write nothing.
inline constexpr char kMeshThreadsConstant[] = "mlr.mesh.threads";
// Called by lower_air_bitcode_to_spirv for the two stages. linked: the visible functions of the stage's MTLLinkedFunctions.
bool lower_mesh_function_to_spirv(const MetallibFunction& fn, std::vector<uint32_t>& out_spirv, std::string& out_error,
                                  const std::vector<const MetallibFunction*>* linked, std::vector<uint32_t>* linked_uses);
// Number of the translator's parts for these stages (tools/translator_id.py): part of their functions' cache keys.
uint64_t mesh_translator_id();
// MLR_MESH_END

// Push-constant layout shared by the translator and metal_runtime's PushConstantsData: 5 u64 members (StageArgs
// table addresses of VS / FS / CS, null buffer, texture-buffer table), then kPcInlineBufs u64 buffer addresses of
// the vertex or compute stage (member kPcFirstInlineBuf..) and kPcInlineBufs of the fragment stage.
constexpr uint32_t kPcFirstInlineBuf = 5;
constexpr uint32_t kPcInlineBufs = 8;
// rbuf_views(): then 2 * kPcInlineBufs u32 view words (member kPcFirstInlineView.., byte offset kPcInlineViewOffset),
// vertex / compute stage first. The StageArgs table holds all 32 view words of a stage at kStageArgsViewOffset.
constexpr uint32_t kPcFirstInlineView = kPcFirstInlineBuf + 2 * kPcInlineBufs;
constexpr uint32_t kPcInlineViewOffset = kPcFirstInlineView * 8;
constexpr uint64_t kStageArgsViewOffset = 592;
// [[texture(64..127)]] (Baldur's Gate 3's lighting and surface-paint kernels): uploaded once a game bound one.
constexpr uint64_t kStageArgsHighTexOffset = 720;
constexpr uint32_t kMaxStageTextures = 128;
// GPU-fault deny lists are carried over from cache versions >= this one. Raise it to kShaderCacheVersion when a
// translator fix may cure shaders on the list, so they are retried once (v9 retried v8's: 85e8 hung on
// simdgroup barriers; v10 retries 704 / 7249, whose wild pointer reads the wild-address guard now catches;
// v11 retries 9e8b / 85e8 / 7249, which faulted or hung in flattened form; v12 retries 9e8b, whose loop over a
// light list never ended while the list builders ran as stubs, and 0cbe, blamed for a hang older than the
// breadcrumb window; v13 retries 85e8 / 9e8b / 704f / 6f86 / 28ef, blamed one per launch in a cascade under
// 0.1.12 while blits into texture buffers -- the light-list counters among them -- were silently dropped);
// v14 retries 704f / 85e8 / 5a84: the real cause was thread_index_in_threadgroup == 0 in every thread, so cs:9e8b
// appended each tile once per thread and ran its tile list over into the indirect-dispatch args);
// v16 retries everything: vector constants read as zero in every shader before it (light-list counter reset).
// v17 retries everything again: 0.1.37's cs:53f4 fault followed the bindless-table overflow.
// v18 retries fs:321008e15d34 and vs:8ff2864ab299 now that cs:aa95aea3ad5d initializes prefixSum2[0] and uses SMax.
// v19 retries cs:53f4e96f7f11 with clamped local array OpAccessChain indices and split heavy-dispatch submissions.
// v20 retries cs:53f4e96f7f11 (depth-compare sampling fixed) and cs:a5598497d616 (barriers out of the loop).
constexpr uint32_t kGpuFaultCarryFromVersion = 20;
// Retry without a cache version bump: deny-list lines are stamped "e<epoch>" when recorded, and lines older than
// this epoch (unstamped lines count as epoch 0) are dropped at load, so their shaders run for real once more.
// Epoch 1 (0.1.25): retries cs:9e8b, blamed in 0.1.24 when real depth buffers arrived (light-list counter
// investigation, docs/workarounds.md section 2).
// Epoch 2 (0.1.31): retries cs:9e8b again (faulted in 0.1.29: its counter is never reset); the run logs who
// writes the counter (BUFUTIL / LLMEM) before the fault.
// Epoch 3 (0.1.34): same retry; 0.1.31 confirmed the fault (frame 837, counter overflow).
// Epoch 4 (0.1.37): root cause fixed in 0.1.36 (compute PSOs now retain their MTLFunction, so the engine's
// ClearBufferCompute / CopyBufferCompute counter resets run); cs:9e8b gets its real code back.
// Epoch 5 (0.1.51): retries cs:53f4e96f7f11 (still faulting in 0.1.50 with v20 depth-compare sampling) with
// 53F4DIAG/53F4SLOT logging which shadow-map texture and sampler slot each dispatch references.
// Epoch 6 (0.1.120): entries blamed on Qualcomm's driver before the u64 split fix.
// Epoch 7 (0.1.122): cs:cb1171c82ba1 (light lists) retried on that driver with maximal reconvergence requested
// (no effect, withdrawn). Epoch 8 (0.1.124): retried with broadcasts that never name a lane that is not running.
// From 0.1.123 an entry also names its driver and applies only there.
// Epoch 9 (0.1.190): cs:9e8b1960c266 -- the volumetric fog -- was blamed once on Turnip (2026-11-26, between 19:50 and
// 20:41; the log of that run is lost) and ran as a stub there from then on: no volumetric fog, lighting wrong, and the
// fog volume never written, so distant geometry showed as black silhouettes (colourful garbage with heap aliasing)
// on Turnip only. Hours of race hunting followed before the stub was noticed (docs/optimization-audit-4.md, P6).
// Epoch 10 (cache v44): every entry retried after the translator correctness round (layout, alignment, decoder);
// a fault the old translation caused should not keep its shader a stub.
constexpr uint32_t kGpuFaultRetryEpoch = 10;
// A shader runs as a stub only after this many DEVICE_LOSTs blamed on it on one driver within the current epoch.
// The breadcrumb blame is a guess (the first unfinished unit; the heaviest shaders are the likeliest to be caught in
// flight), and one wrong guess disabled the fog for good. A shader that really faults costs one more crash.
constexpr uint32_t kGpuFaultStrikes = 2;

// Enables the on-disk SPIR-V cache used by translate_air_to_spirv(). Creates <root_dir>/v<N>/,
// removes stale v* siblings and returns the versioned directory ("" = cache disabled).
// Also loads <dir>/gpu_faults.txt: shaders listed there kGpuFaultStrikes times for `driver_tag` (the Vulkan driver of
// this run: "system" or the custom driver's library name) are translated as stubs; entries recorded on another driver
// stay in the file and do not apply.
std::string init_shader_disk_cache(const std::string& root_dir, const std::string& driver_tag = "system");
// The number of the compiler for Metal source (tools/translator_id.py msl): with another one, nothing made from source is
// taken from the cache any more.
uint64_t msl_translator_id();
void get_shader_disk_cache_stats(uint64_t& hits, uint64_t& stores);
// Of the stores: functions that translated to the words of another one (note_cached_words).
uint64_t shader_stores_of_known_words();

// Ahead-of-time translation (0.1.292): every vertex, fragment and compute function of the metallibs embedded in
// `files` (the game's shader cache files, read only) is translated into the SPIR-V disk cache unless its entry is
// already there, so the first newFunctionWithName of a shader the game has not used yet finds it on disk. Each file
// is done once per cache variant: <cache dir>/pretranslated.txt remembers path, size, mtime and the variant suffix.
// `stop` (may be null) ends the walk early. Call from a background thread; the cache must be initialised.
struct PretranslateStats {
    uint32_t files_done = 0, files_skipped = 0;  // walked now / already done in an earlier run
    uint64_t libs = 0, functions = 0, cached = 0, translated = 0, fallbacks = 0, failed = 0, other_stages = 0;
    uint64_t spirv_bytes = 0;
    double seconds = 0;
};
PretranslateStats pretranslate_metallib_files(const std::vector<std::string>& files, const std::atomic<bool>* stop);
// Shaders this run translates as stubs because of gpu_faults.txt (the game's picture is incomplete): shown in the
// in-game overlay; the launcher lists the file and can reset it.
uint32_t gpu_fault_stub_count();

// Appends a shader tag ("cs:<12 hex>", as in shader_stage_tag + shader_hash_hex(fn, 6)) that GPU forensics blamed
// for a DEVICE_LOST to gpu_faults.txt. Returns how many faults are now blamed on it with this driver (it runs as a
// stub from the next launch once that reaches kGpuFaultStrikes), or 0 when nothing was recorded.
uint32_t record_gpu_fault_shader(const std::string& tag, const std::string& context);

// Minimal valid stage module: vertex = degenerate position, fragment = magenta, compute = empty.
std::vector<uint32_t> build_stub_spirv(ShaderStage stage);

// The shader dump folder the launcher asked for (MetalDebugOptions::dump_dir; "" = dumps off). A shader that translates
// with warnings has its AIR and SPIR-V written there as airwarn_<tag>.{air.bc,spv,warnings.txt}, and
// MACHLATOR_SHADER_AUDIT (non-empty, not "0") reads no shader from the disk cache, so every shader translates — and is
// audited — on this run even when its SPIR-V is already cached (shader cache bumps aside).
const std::string& shader_dump_dir();
// Set once with the launcher's options (set_debug_options): where the audit writes a shader that translated with
// warnings. Declared here because the two live in different translation units.
void set_shader_dump_dir(const std::string& dir);
// MACHLATOR_SHADER_AUDIT (non-empty, not "0"): every shader is translated on this run — the function index and the disk
// cache are not consulted — so each translation's warnings are logged under its tag. Asked by known_function() too.
bool shader_audit_enabled();

// Real implementations of the engine's runtime-compiled buffer helpers (CopyBufferCompute,
// CopyBufferRender, ClearBufferCompute, ClearBufferRender). Empty for any other name.
std::vector<uint32_t> build_buffer_util_spirv(const std::string& name);

// Global AIR->SPIR-V translation counters (process lifetime).
struct ShaderTranslationStats {
    // Index: 0 = vertex, 1 = fragment, 2 = compute, 3 = other stages.
    uint64_t translated[4]{};
    uint64_t fallback[4]{};
    uint64_t passthrough = 0;
    // Fallback reasons sorted by descending count (truncated to the requested size).
    std::vector<std::pair<std::string, uint64_t>> top_reasons;
};
void get_shader_translation_stats(ShaderTranslationStats& out, size_t max_reasons = 10);
uint64_t shader_translation_total();

// Short stage tag ("vs", "fs", "cs", "other") for logs and dump file names.
const char* shader_stage_tag(ShaderStage stage);
// Lowercase hex of the first `bytes` bytes of the metallib function hash.
std::string shader_hash_hex(const MetallibFunction& fn, size_t bytes = 8);

// Debug vertex stub: emits a fullscreen triangle from VertexIndex (vid 0..2), position only.
std::vector<uint32_t> build_debug_fullscreen_vs_spirv();

struct BitcodeRecord {
    enum class Kind { EnterSubblock, EndBlock, Record };
    Kind kind = Kind::Record;
    uint32_t block_id = 0;      // For EnterSubblock: subblock id; for Record/EndBlock: current block id
    uint32_t rec_code = 0;
    const std::vector<uint64_t>* ops = nullptr;
    const std::vector<uint8_t>* blob = nullptr;
    bool* skip_block = nullptr;  // EnterSubblock: set it to go on after the block; it gives no EndBlock then
};

// Shared LLVM Bitcode bitstream walker used by both summary inspection and AIR->SPIR-V lowering.
bool walk_llvm_bitcode(
    const uint8_t* data,
    size_t size,
    const std::function<void(const BitcodeRecord&)>& visitor,
    std::string& out_error);

// Full LLVM 15+ AIR bitcode IR -> SPIR-V 1.5 lowering (air_lower.hpp, air_lower*.cpp).
// `linked`: for a ray-generation kernel, the functions of its pipeline's MTLLinkedFunctions, in that order. They
// are built into the kernel's module; a function's index + 1 is the id by which visible / intersection function
// tables name it (0 = no function). See docs/raytracing.md, section 5.
// `linked_uses` (optional): per linked function, the number of call sites that got a copy of its body; 0 means no
// call of the kernel can reach it (wrong signature or another payload struct).
bool lower_air_bitcode_to_spirv(
    const MetallibFunction& fn,
    std::vector<uint32_t>& out_spirv,
    std::string& out_error,
    const std::vector<const MetallibFunction*>* linked = nullptr,
    std::vector<uint32_t>* linked_uses = nullptr);

// Ray tracing ABI shared by the translator and the runtime (docs/raytracing.md, section 5).
// Top-level acceleration structures: a descriptor array indexed by the low bits of the structure's gpuResourceID
// (Qualcomm's compiler rejects OpConvertUToAccelerationStructureKHR, so it cannot be an address). It is a set of
// its own, bound only for ray tracing pipelines: the shared set 0 and every other pipeline stay as they are.
constexpr uint32_t kRtAccelSet = 1;
constexpr uint32_t kRtAccelBinding = 0;
constexpr uint32_t kRtAccelSlots = 16;  // power of two
// A visible / intersection function table's gpuResourceID is the address of
//   { u32 count; u32 function_id[count]; u32 zero; }
// (the trailing zero is what an out-of-range index reads).

// Minimal SPIR-V 1.3/1.5 binary builder for Metal->Vulkan shader generation & tests.
class SpirvBuilder {
public:
    explicit SpirvBuilder(uint32_t addressing_model = 0 /* Logical */, uint32_t version = 0x00010300u);

    // The memory of the long sections, handed from one module to the next (empty, only their capacity counts): growing
    // them anew for each is most of the bytes a module asks for. adopt: before the first word is written.
    struct Buffers {
        std::vector<uint32_t> functions, types_consts, annotations, result_types;
        size_t bytes() const {
            return (functions.capacity() + types_consts.capacity() + annotations.capacity() + result_types.capacity()) * 4;
        }
    };
    void adopt(Buffers&& b);
    Buffers take_buffers();

    uint32_t alloc_id() { return next_id_++; }
    void add_capability(uint32_t cap);
    void add_extension(const char* ext);
    uint32_t import_ext_inst(const char* name);
    void set_memory_model(uint32_t addr_model, uint32_t mem_model);
    void add_entry_point(uint32_t exec_model, uint32_t fn_id, const char* name, const std::vector<uint32_t>& iface);
    void add_execution_mode(uint32_t fn_id, uint32_t mode, std::initializer_list<uint32_t> params = {});
    void add_decorate(uint32_t target, uint32_t decoration, std::initializer_list<uint32_t> params = {});
    void add_name(uint32_t target, const char* name);  // OpName
    void add_member_decorate(uint32_t struct_type, uint32_t member, uint32_t decoration, std::initializer_list<uint32_t> params = {});

    uint32_t type_void();
    uint32_t type_bool();
    uint32_t type_int(uint32_t width, uint32_t signedness);
    uint32_t type_float(uint32_t width);
    uint32_t type_vector(uint32_t comp_type, uint32_t count);
    // Total bit width of an existing int/float scalar or vector type (0 = not one); creates nothing.
    uint32_t numeric_type_bits(uint32_t type_id) const;
    // The type / constant declaration of `id` (opcode and the words after the result id); false when `id` is not
    // declared in the types-and-constants section. Linear scan: for rare paths only.
    bool find_decl(uint32_t id, uint32_t& opcode, std::vector<uint32_t>& operands) const;
    uint32_t type_array(uint32_t elem_type, uint32_t len_const_id);
    uint32_t type_runtime_array(uint32_t elem_type);
    uint32_t type_struct(const std::vector<uint32_t>& members);
    // A new struct type that is never returned by type_struct (for structs that get their own decorations).
    uint32_t type_struct_unique(const std::vector<uint32_t>& members);
    uint32_t type_pointer(uint32_t storage_class, uint32_t pointee);
    uint32_t type_function(uint32_t ret_type, const std::vector<uint32_t>& params);
    uint32_t type_image(uint32_t sampled_type, uint32_t dim, uint32_t depth, uint32_t arrayed, uint32_t ms, uint32_t sampled, uint32_t format);
    uint32_t type_sampler();
    // A type declared by its opcode alone: OpTypeAccelerationStructureKHR (5341), OpTypeRayQueryKHR (4472).
    uint32_t type_plain(uint16_t opcode);
    uint32_t type_sampled_image(uint32_t img_type);

    uint32_t const_bool(bool v);
    uint32_t const_u8(uint8_t v);
    uint32_t const_u16(uint16_t v);
    uint32_t const_u32(uint32_t v);
    uint32_t const_i32(int32_t v);
    uint32_t const_u64(uint64_t v);
    uint32_t const_i64(int64_t v);
    uint32_t const_f32(float v);
    uint32_t const_f16_bits(uint16_t bits);
    uint32_t const_null(uint32_t type_id);
    uint32_t const_undef(uint32_t type_id);
    uint32_t const_composite(uint32_t type_id, const std::vector<uint32_t>& constituents);
    // OpSpecConstant (32-bit scalar) decorated with SpecId; never deduplicated.
    uint32_t spec_const_u32(uint32_t type_id, uint32_t default_value, uint32_t spec_id);
    uint32_t spec_const_composite(uint32_t type_id, const std::vector<uint32_t>& constituents);
    uint32_t spec_const_op(uint32_t type_id, uint32_t opcode, const std::vector<uint32_t>& operands);  // OpSpecConstantOp
    uint32_t add_variable(uint32_t ptr_type_id, uint32_t storage_class, uint32_t initializer = 0);

    void begin_function(uint32_t ret_type_id, uint32_t fn_id, uint32_t fn_type_id);
    uint32_t add_label();
    void add_label_id(uint32_t id);
    // Changes with every block (and function) begun: an id emitted under the same number is in the block being written.
    uint32_t blocks_begun() const { return blocks_begun_; }
    void emit_op(uint16_t opcode, std::span<const uint32_t> operands);
    // The braced form, emit_op(op, {a, b, c}), which nearly every call site uses: no temporary vector (one heap
    // allocation per emitted instruction until this overload existed).
    void emit_op(uint16_t opcode, std::initializer_list<uint32_t> operands);
    size_t emit_placeholder_op(uint16_t opcode, size_t operand_count);
    void patch_function_word(size_t idx, uint32_t val);
    void end_function();
    // Current size (in words) of the function section; used as an insertion mark.
    size_t function_words() const { return functions_.size(); }
    // Inserts raw instruction words into the function section at `pos` (e.g. late OpVariables at the
    // top of the entry block). Invalidates placeholder indices located after `pos`.
    void insert_function_words(size_t pos, const std::vector<uint32_t>& words);
    // Result type of an id produced by emit_op() (0 when unknown, e.g. constants and globals).
    uint32_t result_type_of(uint32_t id) const;

    std::vector<uint32_t> finalize() const;

private:
    static void push_word(std::vector<uint32_t>& out, uint16_t opcode, std::span<const uint32_t> words);
    static void push_word(std::vector<uint32_t>& out, uint16_t opcode, std::initializer_list<uint32_t> words);
    static void push_words(std::vector<uint32_t>& out, uint16_t opcode, const uint32_t* words, size_t count);
    static void push_joined(std::vector<uint32_t>& out, uint16_t opcode, std::initializer_list<uint32_t> head, std::span<const uint32_t> tail);
    static void push_str(std::vector<uint32_t>& out, const char* s);
    void note_result_type(uint16_t opcode, const uint32_t* operands, size_t count);

    uint32_t next_id_ = 1;
    uint32_t blocks_begun_ = 0;
    uint32_t version_ = 0x00010300u;
    uint32_t addr_model_ = 0;
    uint32_t mem_model_ = 1;  // GLSL450
    std::vector<uint32_t> caps_;
    std::vector<uint32_t> exts_;
    std::vector<uint32_t> ext_imports_;
    std::vector<uint32_t> entry_points_;
    std::vector<uint32_t> exec_modes_;
    std::vector<uint32_t> names_;
    std::vector<uint32_t> annotations_;
    std::vector<uint32_t> types_consts_;
    std::vector<uint32_t> functions_;
    // Result type by result id of the instructions emit_op wrote (0 = unknown). Indexed by id: an unordered_map here
    // cost one node allocation per emitted instruction.
    std::vector<uint32_t> fn_result_types_;

    std::unordered_set<uint32_t> cap_set_;
    std::unordered_set<std::string> ext_set_;
    uint32_t t_void_ = 0;
    uint32_t t_bool_ = 0;
    uint32_t t_sampler_ = 0;
    std::unordered_map<uint32_t, uint32_t> t_plain_;
    std::unordered_map<uint64_t, uint32_t> t_ints_;
    std::unordered_map<uint32_t, uint32_t> t_floats_;
    std::unordered_map<uint64_t, uint32_t> t_vecs_;
    std::unordered_map<uint64_t, uint32_t> t_arrays_;
    std::unordered_map<uint32_t, uint32_t> t_rarrays_;
    std::unordered_map<uint64_t, uint32_t> t_ptrs_;
    std::unordered_map<uint32_t, uint32_t> t_sampled_imgs_;
    std::unordered_map<std::string, uint32_t> t_structs_;
    std::unordered_map<std::string, uint32_t> t_funcs_;
    std::unordered_map<std::string, uint32_t> t_imgs_;
    uint32_t c_true_ = 0;
    uint32_t c_false_ = 0;
    std::unordered_map<uint32_t, uint32_t> c_u32_;
    std::unordered_map<int32_t, uint32_t> c_i32_;
    std::unordered_map<uint64_t, uint32_t> c_u64_;
    std::unordered_map<uint32_t, uint32_t> c_f32_;
    std::unordered_map<uint16_t, uint32_t> c_f16_;
    std::unordered_map<uint32_t, uint32_t> c_null_;
    std::unordered_map<uint32_t, uint32_t> c_undef_;
};

}  // namespace machlator::gfx::metal
