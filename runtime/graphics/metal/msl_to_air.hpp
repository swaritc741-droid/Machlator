// MSL source compiler: Metal Shading Language text -> AirModule (air_module.hpp) -> SPIR-V through the existing
// AIR lowering (lower_air_module_to_spirv). For games that hand the driver MSL source (newLibraryWithSource:) instead
// of a metallib -- Unity's HLSLcc output first (Disco Elysium, Unity 2020.3).
//
// Stages:
//   msl_preprocess.cpp  #define / #if / #include (built in) -- line structure kept for diagnostics;
//   msl_lexer.cpp       tokens with line:column;
//   msl_parser.cpp      syntax tree of the subset (msl_parser.hpp);
//   msl_to_air.cpp      types, implicit conversions, Metal buffer layout, and the AirModule the AIR decoder
//                       would produce for the same function compiled by Apple's compiler: values, instructions in
//                       basic blocks (locals as allocas, loads / stores, GEPs into buffers, swizzles as shuffles,
//                       air.* calls for the standard library and textures), parameter and output metadata.
//
// Own implementation (no clang / LLVM). The subset is what generators emit for vertex and fragment functions;
// a construct outside it fails the compilation with "line:col: message" -- never a silent stub.

#pragma once

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "air_module.hpp"
#include "metal_shaders.hpp"

namespace machlator::gfx::metal::msl {

struct MslOptions {
    // Extra object-like macros (MTLCompileOptions.preprocessorMacros, or what the engine prepends), after the
    // built-in __METAL_VERSION__ / __HAVE_FMA__ / __METAL_MACOS__.
    std::vector<std::pair<std::string, std::string>> defines;
    // Function constant values (newFunctionWithName:constantValues:): `constant T x [[function_constant(i)]]` takes
    // the value given for index i (or name x); without one it is undefined: is_function_constant_defined(x) is
    // false, a parameter with [[function_constant(x)]] does not exist, and reading x gives 0 (logged).
    std::vector<FunctionConstantValue> constants;
};

// A function constant as a source declares it: `constant T name [[function_constant(index)]]`.
struct FunctionConstantName {
    uint32_t index = 0;
    std::string name;
};

struct MslEntryPoint {
    std::string name;
    ShaderStage stage = ShaderStage::Unknown;
};

// The functions below run on a thread of their own with a deep stack, one for each call. Several calls made within f share
// the one f runs on: making it and giving its pages back takes as long as compiling a small function. f must not throw.
void on_compile_stack(const std::function<void()>& f);

// Entry points (vertex / fragment / kernel functions) of a source, in source order.
bool list_msl_entry_points(const std::string& source, const MslOptions& opts, std::vector<MslEntryPoint>& out,
                           std::string& err);

// Compiles the entry point `entry` (empty: the source's only one) into `out` and fills out_fn's name and stage
// (no bitcode) for lower_air_module_to_spirv. False with "line:col: message" in `err`. constants_read: the function
// constants the result depends on; with other values for the rest it is the same.
bool compile_msl_to_air(const std::string& source, const std::string& entry, const MslOptions& opts,
                        air::AirModule& out, MetallibFunction& out_fn, std::string& err,
                        std::vector<FunctionConstantName>* constants_read = nullptr);

// The buffers, textures and samplers of a function of a library made from source (make_msl_function, specialised or not)
// as pipeline reflection lists them: what air_function_params answers for a compiled library. False with `err` when the
// source cannot be read.
bool msl_function_params(const MetallibFunction& fn, std::vector<air::AirParamMeta>& out, std::string& err);

// Whether lower_air_module_to_spirv takes the modules compile_msl_to_air makes of mesh and object functions; without it a
// library with such a function is refused (metal_runtime_shader_library.inl).
constexpr bool kMeshModulesLowered = true;

// The whole pipeline: compile_msl_to_air + lower_air_module_to_spirv.
bool compile_msl_to_spirv(const std::string& source, const std::string& entry, const MslOptions& opts,
                          std::vector<uint32_t>& out_spirv, MetallibFunction& out_fn, std::string& err);

// A library made from source (newLibraryWithSource:) holds one MetallibFunction per entry point whose `bitcode` packs
// the source, the defines and the entry name behind the magic "MLRMSL01" (and `hash` is derived from those bytes): the
// shader disk cache then keys it by text + options + entry like any metallib function, and translate_air_to_spirv
// compiles it with compile_msl_function_to_spirv (which also takes such a function specialised with function constant
// values, make_specialized_function in metal_shaders.hpp).
bool is_msl_function(const MetallibFunction& fn);
void make_msl_function(const std::string& source, const MslOptions& opts, const MslEntryPoint& entry,
                       MetallibFunction& out);
bool unpack_msl_function(const MetallibFunction& fn, std::string& source, std::string& entry, MslOptions& opts);
bool compile_msl_function_to_spirv(const MetallibFunction& fn, std::vector<uint32_t>& out_spirv, std::string& err);

// A source is compiled in whole when its library is made, for the errors, and each function again when the game asks for it.
// What the first one gave waits here a while (20 s, at most 64 MiB of them), and compile_msl_function_to_spirv takes it instead of
// compiling, unless the function was given values for constants it depends on. `fn` is make_msl_function's.
void keep_checked_function(const MetallibFunction& fn, air::AirModule&& mod, std::vector<FunctionConstantName> constants_read);
void forget_old_checked_functions();  // from time to time: frees up to two that nobody came for
uint64_t checked_functions_used();

// 128 bits and the length: what a source or a packed function is known by, here and in the files of earlier runs
// (metal_runtime_msl_known.hpp: a change here needs a new version there).
struct ContentKey {
    uint64_t a = 0, b = 0, size = 0;
    bool operator==(const ContentKey&) const = default;
};
inline ContentKey content_key(const void* data, size_t size) {
    // Eight bytes at a time, two lanes: only told apart from other contents, never stored beside a hash of another kind.
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t a = 0x9e3779b97f4a7c15ULL ^ size, b = 0xc2b2ae3d27d4eb4fULL + size;
    const auto mix = [&](uint64_t w) {
        a = (a ^ w) * 0xff51afd7ed558ccdULL;
        a ^= a >> 32;
        b = (b + w) * 0xc4ceb9fe1a85ec53ULL;
        b ^= b >> 29;
    };
    size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        mix(w);
    }
    uint64_t last = 0;
    for (size_t k = 0; i + k < size; ++k) last |= static_cast<uint64_t>(p[i + k]) << (8 * k);
    mix(last);
    mix(size);
    return {a, b, size};
}

// The layout of the argument buffer such a function reads at [[buffer(index)]] (a struct with [[id(n)]] members), what
// air_argument_buffer_layout answers for a function of a compiled library; false with `err` when there is none.
bool msl_argument_buffer_layout(const MetallibFunction& fn, uint32_t buffer_index, air::AirParamMeta& out, std::string& err);

// [[user(name)]] of a varying -> the name the lowering assigns a Location by (air_lower.hpp varying_location):
// Unity's semantics (TEXCOORD0-13, INTERP0-19, COLOR0-3, NORMAL0, SV_InstanceID0, ...) become locn0..locn22; other
// names stay.
std::string varying_link_name(const std::string& user_name);

}  // namespace machlator::gfx::metal::msl
