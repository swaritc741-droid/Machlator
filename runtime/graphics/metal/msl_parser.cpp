// MSL parser (msl_parser.hpp).

#include "msl_parser.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace machlator::gfx::metal::msl {

bool is_builtin_type_name(std::string_view n) {
    static const auto kNames = [] {
        std::set<std::string> s{"void",        "sampler",      "texture1d",  "texture2d",     "texture3d",
                                "texturecube", "texture2d_ms", "depth2d",    "depth2d_array", "depthcube",
                                "texture2d_array", "texturecube_array", "depthcube_array", "texture_buffer",
                                "depth2d_ms", "texture2d_ms_array",
                                // atomics in device / threadgroup memory
                                "atomic_uint", "atomic_int", "atomic_float",
                                // mesh and object functions: the mesh being written, the grid of mesh threadgroups
                                "mesh", "mesh_grid_properties",
                                // SIMD-group matrices
                                "simdgroup_half8x8", "simdgroup_float8x8",
                                // variable rasterization rate (an identity map here: msl_to_air.cpp)
                                "rasterization_rate_map_decoder", "rasterization_rate_map_data",
                                // tessellation: factor buffer records, post-tessellation control points
                                "MTLTriangleTessellationFactorsHalf", "MTLQuadTessellationFactorsHalf",
                                "patch_control_point",
                                // the argument records of indirect draws and dispatches (msl_to_air.cpp, collect_structs)
                                "MTLDrawPrimitivesIndirectArguments", "MTLDrawIndexedPrimitivesIndirectArguments",
                                "MTLDrawPatchIndirectArguments", "MTLDispatchThreadgroupsIndirectArguments",
                                "MTLStageInRegionIndirectArguments",
                                // a helper template's return type, from its return statements (ANGLE)
                                "auto"};
        for (const char* b : {"bool", "char", "uchar", "short", "ushort", "int", "uint", "long", "ulong", "half",
                              "float", "double"}) {
            s.insert(b);
            for (const char* n : {"2", "3", "4"}) s.insert(std::string(b) + n);
            for (const char* m : {"2x2", "2x3", "2x4", "3x2", "3x3", "3x4", "4x2", "4x3", "4x4"}) {
                if (std::string(b) == "half" || std::string(b) == "float") s.insert(std::string(b) + m);
            }
        }
        for (const char* b : {"float", "half", "int", "uint", "short", "ushort", "char", "uchar"}) {
            for (const char* n : {"2", "3", "4"}) s.insert(std::string("packed_") + b + n);
        }
        s.insert("vec");  // metal::vec<T, N>
        // By hash, a quarter full at most: asked about nearly every word of a source.
        std::array<std::string, 1024> table;
        for (const std::string& x : s) {
            size_t i = Names::hash(x) % table.size();
            while (!table[i].empty()) i = (i + 1) % table.size();
            table[i] = x;
        }
        return table;
    }();
    for (size_t i = Names::hash(n) % kNames.size(); !kNames[i].empty(); i = (i + 1) % kNames.size()) {
        if (kNames[i] == n) return true;
    }
    return false;
}

namespace {

struct ParseError {
    SrcLoc loc;
    std::string msg;
};

bool is_qualifier(std::string_view s) {
    return s == "const" || s == "constexpr" || s == "static" || s == "constant" || s == "device" || s == "thread" ||
           s == "threadgroup" || s == "object_data" || s == "volatile" || s == "inline";
}

// What a function of the pipeline is called: `vertex T f(...)` or, the only spelling of the last two, `[[mesh]] T f(...)`.
bool is_stage(std::string_view s) {
    return s == "vertex" || s == "fragment" || s == "kernel" || s == "mesh" || s == "object";
}

// Ray tracing (<metal_raytracing>) is not translated from source: these names say so instead of "unknown type".
bool is_raytracing_name(std::string_view n) {
    return n == "raytracing" || n == "acceleration_structure" || n == "instance_acceleration_structure" ||
           n == "primitive_acceleration_structure" || n == "intersection_query" || n == "intersector" ||
           n == "intersection_function_table" || n == "visible_function_table";
}

#include "msl_templates.inl"

class Parser {
public:
    Parser(std::vector<Token>&& t, Program& p) : toks_(std::move(t)), prog_(p) {
        // The rewritings below go over all tokens: only those whose words the source has.
        bool gnu = false, c_names = false, typedefs = false, angle = false, arrays = false, unnamed = false, templates = false;
        for (size_t i = 0; i < toks_.size(); ++i) {
            if (toks_[i].kind != Token::Ident) continue;
            const std::string_view w = toks_[i].text;
            switch (w[0]) {
                case '_': gnu = gnu || w == "__attribute__"; break;
                case 'A': angle = angle || w.substr(0, 6) == "ANGLE_"; break;
                case 'a': arrays = arrays || w == "array"; break;
                case 'c': templates = templates || (w == "class" && TemplateLowering::wanted(toks_, i)); break;
                case 'm': c_names = c_names || w.substr(0, 7) == "matrix_"; break;
                case 'n': unnamed = unnamed || (w == "namespace" && i + 1 < toks_.size() && toks_[i + 1].text == "{"); break;
                case 's':
                    c_names = c_names || w == "signed" || w.substr(0, 5) == "simd_";
                    templates = templates || (w == "struct" && TemplateLowering::wanted(toks_, i));
                    break;
                case 't':
                    typedefs = typedefs || w == "typedef";
                    templates = templates || (w == "template" && TemplateLowering::wanted(toks_, i));
                    break;
                case 'u':
                    c_names = c_names || w == "unsigned";
                    typedefs = typedefs || (w == "using" && i + 2 < toks_.size() && toks_[i + 2].text == "=");
                    break;
                case 'v': c_names = c_names || w.substr(0, 7) == "vector_"; break;
                default: break;
            }
        }
        if (unnamed) toks_ = open_unnamed_namespaces(toks_);
        if (gnu) toks_ = strip_gnu_attributes(toks_);
        if (c_names || typedefs) toks_ = lower_c_names(toks_);
        if (typedefs) toks_ = expand_typedefs(toks_);
        if (angle) toks_ = lower_angle_texture_envs(lower_angle_trait_templates(toks_));
        if (templates) toks_ = TemplateLowering(prog_.names).run(toks_);
        if (arrays) toks_ = lower_metal_array_decls(toks_);
    }

    // ANGLE's Metal back end (libGLESv2.dylib of SDL / cocos2d-x games) passes every GLSL sampler around as an
    // ANGLE_TextureEnv<T> { thread T *texture; thread metal::sampler *sampler; }, gathered in a struct
    // ANGLE_TextureEnvs that the entry point fills with ANGLE_addressof(<texture argument>) and hands to the helper
    // functions; the texture macros read them back as `*env.texture`, `*env.sampler`. A struct of pointers to
    // textures has no AIR form here, so the environments are dissolved before parsing:
    //   - the ANGLE_TextureEnv / ANGLE_TextureEnvs structs, the ANGLE_addressof template, the `ANGLE_TextureEnvs v;`
    //     declaration and the `v.X.texture = ANGLE_addressof(t);` stores are dropped;
    //   - `*v.X.texture` / `*v.X.sampler` become the entry point's texture / sampler arguments t, s;
    //   - a parameter `thread ANGLE_TextureEnvs & v` becomes `thread T & t, thread metal::sampler & s, ...`, and `v`
    //     passed as an argument becomes `t, s, ...` (same names everywhere, so the helpers read the same names).
    static std::vector<Token> lower_angle_texture_envs(const std::vector<Token>& in) {
        bool angle = false;
        for (const auto& t : in) angle = angle || (t.kind == Token::Ident && t.text == "ANGLE_TextureEnv");
        if (!angle) return in;
        const size_t n = in.size();
        auto txt = [&](size_t i) -> std::string_view {
            return i < n && in[i].kind != Token::End ? in[i].text : std::string_view();
        };
        auto match_close = [&](size_t open, const char* o, const char* c) {  // index of the matching closer
            int depth = 0;
            for (size_t j = open; j < n && in[j].kind != Token::End; ++j) {
                if (txt(j) == o) ++depth;
                if (txt(j) == c && --depth == 0) return j;
            }
            return n;
        };
        auto template_start = [&](size_t i) {  // back to `template <...>` right before a declaration, if any
            size_t j = i;
            for (size_t k = 0; k < 12 && j > 0; ++k) {
                --j;
                if (txt(j) == "template") return j;
                if (txt(j) == ";" || txt(j) == "}") break;
            }
            return i;
        };
        std::vector<bool> drop(n, false);
        auto drop_range = [&](size_t a, size_t b) {
            for (size_t k = a; k <= b && k < n; ++k) drop[k] = true;
        };
        struct Env {
            std::string_view name;
            std::vector<Token> type;    // the texture type
            std::string_view tex, smp;  // the entry point's texture and sampler arguments
        };
        std::vector<Env> envs;
        std::set<std::string_view> vars;  // variables / parameters of type ANGLE_TextureEnvs
        for (size_t i = 0; i < n; ++i) {
            if (txt(i) == "struct" && txt(i + 1) == "ANGLE_TextureEnv" && txt(i + 2) == "{") {
                const size_t e = match_close(i + 2, "{", "}");
                drop_range(template_start(i), txt(e + 1) == ";" ? e + 1 : e);
            } else if (txt(i) == "struct" && txt(i + 1) == "ANGLE_TextureEnvs" && txt(i + 2) == "{") {
                const size_t e = match_close(i + 2, "{", "}");
                for (size_t k = i + 3; k < e; ++k) {  // ANGLE_TextureEnv < TYPE > NAME ;
                    if (txt(k) != "ANGLE_TextureEnv" || txt(k + 1) != "<") continue;
                    Env env;
                    int depth = 1;
                    size_t j = k + 2;
                    for (; j < e && depth > 0; ++j) {
                        if (txt(j) == "<") ++depth;
                        if (txt(j) == ">") --depth;
                        if (txt(j) == ">>") {
                            if (depth == 2) {  // `T<float>>`: the first '>' closes the type's own list
                                Token gt = in[j];
                                gt.text = ">";
                                env.type.push_back(gt);
                            }
                            depth -= 2;
                        }
                        if (depth > 0) env.type.push_back(in[j]);
                    }
                    if (j < e && in[j].kind == Token::Ident) env.name = txt(j);
                    if (!env.name.empty()) envs.push_back(std::move(env));
                    k = j;
                }
                drop_range(i, txt(e + 1) == ";" ? e + 1 : e);
            } else if (txt(i) == "ANGLE_addressof" && txt(i + 1) == "(" && i > 0 && txt(i - 1) == "*") {
                const size_t close = match_close(i + 1, "(", ")");
                if (txt(close + 1) == "{") drop_range(template_start(i), match_close(close + 1, "{", "}"));
            } else if (txt(i) == "ANGLE_TextureEnvs") {
                size_t j = i + 1;
                if (txt(j) == "&") ++j;
                if (j < n && in[j].kind == Token::Ident) vars.insert(txt(j));
            }
        }
        if (vars.empty()) {
            std::vector<Token> out;
            for (size_t i = 0; i < n; ++i) {
                if (!drop[i]) out.push_back(in[i]);
            }
            return out;
        }
        auto env_of = [&](std::string_view name) -> Env* {
            for (auto& e : envs) {
                if (e.name == name) return &e;
            }
            return nullptr;
        };
        // v . X . texture = ANGLE_addressof ( t ) ;
        for (size_t i = 0; i + 9 < n; ++i) {
            if (!vars.count(txt(i)) || txt(i + 1) != "." || txt(i + 3) != "." || txt(i + 5) != "=" ||
                txt(i + 6) != "ANGLE_addressof" || txt(i + 7) != "(" || txt(i + 9) != ")") {
                continue;
            }
            Env* e = env_of(txt(i + 2));
            if (e == nullptr) continue;
            (txt(i + 4) == "texture" ? e->tex : e->smp) = txt(i + 8);
            drop_range(i, txt(i + 10) == ";" ? i + 10 : i + 9);
        }
        auto tok = [](const Token& at, Token::Kind k, std::string_view text) {
            Token t = at;
            t.kind = k;
            t.text = text;
            return t;
        };
        std::vector<Token> out;
        out.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            if (drop[i]) continue;
            const Token& t = in[i];
            if (t.kind == Token::Ident && t.text == "ANGLE_TextureEnvs") {
                size_t j = i + 1;
                const bool ref = txt(j) == "&";
                if (ref) ++j;
                if (!ref && txt(j + 1) == ";") {  // the entry point's `ANGLE_TextureEnvs v;`
                    i = j + 1;
                    continue;
                }
                // a parameter: the texture and sampler of every environment (an address space before it is
                // repeated before each of them)
                std::string_view space;
                if (!out.empty() && out.back().kind == Token::Ident &&
                    (out.back().text == "thread" || out.back().text == "constant" || out.back().text == "device")) {
                    space = out.back().text;
                    out.pop_back();
                }
                bool first = true;
                for (const auto& e : envs) {
                    for (int which = 0; which < 2; ++which) {
                        if (!first) out.push_back(tok(t, Token::Punct, ","));
                        first = false;
                        out.push_back(tok(t, Token::Ident, space.empty() ? std::string_view("thread") : space));
                        if (which == 0) {
                            for (const auto& x : e.type) out.push_back(x);
                        } else {
                            out.push_back(tok(t, Token::Ident, "metal"));
                            out.push_back(tok(t, Token::Punct, "::"));
                            out.push_back(tok(t, Token::Ident, "sampler"));
                        }
                        out.push_back(tok(t, Token::Punct, "&"));
                        out.push_back(tok(t, Token::Ident, which == 0 ? e.tex : e.smp));
                    }
                }
                i = j;
                continue;
            }
            if (t.kind == Token::Ident && vars.count(t.text)) {
                // `*v.X.texture` / `v.X.sampler`
                if (txt(i + 1) == "." && txt(i + 3) == "." && (txt(i + 4) == "texture" || txt(i + 4) == "sampler")) {
                    if (const Env* e = env_of(txt(i + 2))) {
                        if (!out.empty() && out.back().kind == Token::Punct && out.back().text == "*") out.pop_back();
                        out.push_back(tok(t, Token::Ident, txt(i + 4) == "texture" ? e->tex : e->smp));
                        i += 4;
                        continue;
                    }
                }
                if (txt(i + 1) != ".") {  // passed on as an argument
                    bool first = true;
                    for (const auto& e : envs) {
                        for (const std::string_view* a : {&e.tex, &e.smp}) {
                            if (!first) out.push_back(tok(t, Token::Punct, ","));
                            first = false;
                            out.push_back(tok(t, Token::Ident, *a));
                        }
                    }
                    if (first) {  // no environment at all: the argument disappears, with one comma
                        if (!out.empty() && out.back().text == ",") {
                            out.pop_back();
                        } else if (txt(i + 1) == ",") {
                            ++i;
                        }
                    }
                    continue;
                }
            }
            out.push_back(t);
        }
        return out;
    }

    // `__attribute__((...))` (ANGLE's ANGLE_ALWAYS_INLINE = always_inline) only steers inlining: it is dropped.
    static std::vector<Token> strip_gnu_attributes(const std::vector<Token>& in) {
        std::vector<Token> out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i].kind == Token::Ident && in[i].text == "__attribute__" && i + 1 < in.size() &&
                in[i + 1].kind == Token::Punct && in[i + 1].text == "(") {
                int depth = 0;
                size_t j = i + 1;
                for (; j < in.size(); ++j) {
                    if (in[j].kind != Token::Punct) continue;
                    if (in[j].text == "(") ++depth;
                    if (in[j].text == ")" && --depth == 0) break;
                }
                if (j < in.size()) {
                    i = j;
                    continue;
                }
            }
            out.push_back(in[i]);
        }
        return out;
    }

    // `namespace { ... }`: what is in it is only seen in this source, which is all there is. Its braces go.
    static std::vector<Token> open_unnamed_namespaces(const std::vector<Token>& in) {
        std::vector<Token> out;
        out.reserve(in.size());
        std::vector<bool> braces;  // the open ones: whether it is such a namespace's
        for (size_t i = 0; i < in.size(); ++i) {
            const bool punct = in[i].kind == Token::Punct;
            if (in[i].kind == Token::Ident && in[i].text == "namespace" && i + 1 < in.size() && in[i + 1].text == "{") {
                braces.push_back(true);
                ++i;
                continue;
            }
            if (punct && in[i].text == "{") braces.push_back(false);
            if (punct && in[i].text == "}" && !braces.empty()) {
                const bool of_namespace = braces.back();
                braces.pop_back();
                if (of_namespace) continue;
            }
            out.push_back(in[i]);
        }
        return out;
    }

    // C and <simd/simd.h> spellings: `unsigned int` is uint, vector_float4 / simd_float4 are float4, matrix_float4x4 is
    // float4x4, and `typedef struct [Tag] { ... } Name;` (what Xcode's templates write) is `struct Name { ... };`.
    static std::vector<Token> lower_c_names(const std::vector<Token>& in) {
        const auto is_id = [&](size_t i, const char* s) { return i < in.size() && in[i].kind == Token::Ident && in[i].text == s; };
        const auto punct = [&](size_t i, const char* p) { return i < in.size() && in[i].kind == Token::Punct && in[i].text == p; };
        std::map<size_t, size_t> ends;  // the closing brace of such a typedef -> its tag, or the brace again without one
        std::vector<Token> out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            Token t = in[i];
            if (t.kind == Token::Ident && (t.text == "unsigned" || t.text == "signed")) {
                std::string_view base = "uint";
                for (const char* b : {"uint", "uchar", "ushort", "ulong"}) {
                    if (!is_id(i + 1, b + 1)) continue;
                    base = b;
                    ++i;
                    break;
                }
                t.text = t.text == "unsigned" ? base : base.substr(1);
                out.push_back(std::move(t));
                continue;
            }
            if (t.kind == Token::Ident) {
                for (const char* prefix : {"vector_", "matrix_", "simd_"}) {
                    if (t.text.rfind(prefix, 0) != 0) continue;
                    const std::string_view rest = t.text.substr(std::strlen(prefix));
                    if (is_builtin_type_name(rest) && rest.find_first_of("234") != std::string_view::npos) t.text = rest;
                    break;
                }
            }
            if (is_id(i, "typedef") && is_id(i + 1, "struct")) {
                const bool tag = i + 2 < in.size() && in[i + 2].kind == Token::Ident;
                size_t e = i + (tag ? 3 : 2);
                if (punct(e, "{")) {
                    int depth = 0;
                    for (; e < in.size(); ++e) {
                        if (punct(e, "{")) ++depth;
                        if (punct(e, "}") && --depth == 0) break;
                    }
                    if (e + 2 < in.size() && in[e + 1].kind == Token::Ident && punct(e + 2, ";")) {
                        out.push_back(in[i + 1]);
                        out.push_back(in[e + 1]);
                        ends[e] = tag && in[i + 2].text != in[e + 1].text ? i + 2 : e;
                        i += tag ? 2 : 1;
                        continue;
                    }
                }
            }
            out.push_back(std::move(t));
            if (const auto end = ends.find(i); end != ends.end()) {
                const Token name = in[i + 1], semi = in[i + 2];
                out.push_back(semi);
                if (end->second != i) {  // `using Tag = Name;`
                    Token u = name, eq = semi;
                    u.text = "using";
                    eq.text = "=";
                    for (const Token& x : {u, in[end->second], eq, name, semi}) out.push_back(x);
                }
                i += 2;
            }
        }
        return out;
    }

    // `typedef ushort name;` / `using name = ushort;` at file scope: the name is replaced by the type from there on.
    // Pointer, array and function types stay as they are (and are refused later).
    static std::vector<Token> expand_typedefs(const std::vector<Token>& in) {
        const auto punct = [&](size_t i, const char* p) { return i < in.size() && in[i].kind == Token::Punct && in[i].text == p; };
        std::map<std::string_view, std::vector<Token>> names;
        std::vector<Token> out;
        out.reserve(in.size());
        int depth = 0;
        for (size_t i = 0; i < in.size(); ++i) {
            const Token& t = in[i];
            if (punct(i, "{")) ++depth;
            if (punct(i, "}")) --depth;
            const bool td = depth == 0 && t.kind == Token::Ident && t.text == "typedef";
            const bool us = depth == 0 && t.kind == Token::Ident && t.text == "using" && i + 2 < in.size() &&
                            in[i + 1].kind == Token::Ident && punct(i + 2, "=") &&
                            (i == 0 || !punct(i - 1, ">"));  // not an alias template
            if (td || us) {
                size_t end = i;
                bool plain = true;
                while (end < in.size() && !punct(end, ";")) ++end;
                const size_t from = td ? i + 1 : i + 3, to = td ? end - 1 : end;
                for (size_t k = from; k < to && plain; ++k) {
                    plain = in[k].kind == Token::Ident || in[k].kind == Token::IntLit || punct(k, "<") || punct(k, ">") ||
                            punct(k, ",") || punct(k, "::");
                }
                const size_t name = td ? end - 1 : i + 1;
                if (end < in.size() && to > from && plain && in[from].kind == Token::Ident && in[from].text != "struct" &&
                    in[from].text != "enum" && in[from].text != "union" && in[name].kind == Token::Ident) {
                    std::vector<Token> type;
                    for (size_t k = from; k < to; ++k) {
                        const auto known = in[k].kind == Token::Ident ? names.find(in[k].text) : names.end();
                        if (known == names.end()) type.push_back(in[k]);
                        else type.insert(type.end(), known->second.begin(), known->second.end());
                    }
                    names[in[name].text] = std::move(type);
                    i = end;
                    continue;
                }
            }
            const auto known = t.kind == Token::Ident && !names.empty() ? names.find(t.text) : names.end();
            if (known == names.end() || (i > 0 && (punct(i - 1, ".") || punct(i - 1, "->")))) {
                out.push_back(t);
                continue;
            }
            for (Token r : known->second) {
                r.loc = t.loc;
                out.push_back(std::move(r));
            }
        }
        return out;
    }

    // ANGLE's program prelude builds some GLSL built-ins that also take scalars (sign, length, distance, dot,
    // normalize, ...) from C++ type traits: `ANGLE_enable_if`, `ANGLE_is_scalar`, `ANGLE_scalar_of_t`, and
    // `ANGLE_foo_impl<T>` structs whose static `exec` the helper `ANGLE_foo(T x)` calls. The compiler does not
    // do struct templates; its own built-ins already take scalars where Metal's do not. So the trait and impl
    // templates (top-level `template <...> struct ANGLE_...` and `template <...> using ...`) are dropped, a
    // helper whose body is `return ANGLE_foo_impl<...>::exec(args);` calls `metal::foo(args)` instead, and a
    // return type spelled with a dropped trait becomes `auto`.
    static std::vector<Token> lower_angle_trait_templates(const std::vector<Token>& in) {
        auto P = [&](size_t k, const char* t) {
            return k < in.size() && in[k].kind == Token::Punct && in[k].text == t;
        };
        auto I = [&](size_t k, const char* t) {
            return k < in.size() && in[k].kind == Token::Ident && in[k].text == t;
        };
        // End (exclusive) of a `<...>` list starting at k ('<'); `>>` closes two levels.
        auto angle_end = [&](size_t k) -> size_t {
            int depth = 0;
            for (size_t j = k; j < in.size(); ++j) {
                if (in[j].kind != Token::Punct) continue;
                const std::string_view t = in[j].text;
                if (t == "<") ++depth;
                else if (t == ">") { if (--depth == 0) return j + 1; }
                else if (t == ">>") { depth -= 2; if (depth <= 0) return j + 1; }
                else if (t == ";" || t == "{") return 0;
            }
            return 0;
        };
        // End (exclusive) of a `{...}` block starting at k ('{').
        auto brace_end = [&](size_t k) -> size_t {
            int depth = 0;
            for (size_t j = k; j < in.size(); ++j) {
                if (P(j, "{")) ++depth;
                else if (P(j, "}") && --depth == 0) return j + 1;
            }
            return 0;
        };
        bool any = false;
        for (size_t i = 0; i + 3 < in.size(); ++i)
            if (I(i, "struct") && in[i + 1].kind == Token::Ident && in[i + 1].text.rfind("ANGLE_", 0) == 0 &&
                in[i + 1].text.size() > 5 && in[i + 1].text.compare(in[i + 1].text.size() - 5, 5, "_impl") == 0)
                any = true;
        if (!any) return in;
        std::set<std::string_view> traits;
        std::vector<Token> out;
        out.reserve(in.size());
        int depth = 0;
        for (size_t i = 0; i < in.size(); ++i) {
            if (depth == 0 && I(i, "template") && P(i + 1, "<")) {
                const size_t h = angle_end(i + 1);
                if (h && I(h, "struct") && h + 1 < in.size() && in[h + 1].kind == Token::Ident &&
                    in[h + 1].text.rfind("ANGLE_", 0) == 0 && in[h + 1].text != "ANGLE_TextureEnv") {
                    size_t j = h + 2;
                    while (j < in.size() && !P(j, "{") && !P(j, ";")) ++j;
                    if (P(j, "{")) j = brace_end(j);
                    if (j && P(j, ";")) {
                        traits.insert(in[h + 1].text);
                        i = j;
                        continue;
                    }
                }
                if (h && I(h, "using") && h + 1 < in.size() && in[h + 1].kind == Token::Ident) {
                    size_t j = h;
                    while (j < in.size() && !P(j, ";")) ++j;
                    if (j < in.size()) {
                        traits.insert(in[h + 1].text);
                        i = j;
                        continue;
                    }
                }
                // A helper function template calling an impl struct's exec.
                if (h) {
                    size_t n = h;  // the function name: the identifier before the first '(' at depth 0
                    while (n + 1 < in.size() && !P(n + 1, "(") && !P(n, ";") && !P(n, "{")) ++n;
                    if (n + 1 < in.size() && P(n + 1, "(") && in[n].kind == Token::Ident) {
                        size_t b = n + 1;
                        int pd = 0;
                        for (; b < in.size(); ++b) {
                            if (P(b, "(")) ++pd;
                            else if (P(b, ")") && --pd == 0) break;
                        }
                        ++b;
                        // body: { return X_impl < ... > :: exec ( ... ) ; }
                        if (P(b, "{") && I(b + 1, "return") && b + 2 < in.size() &&
                            in[b + 2].kind == Token::Ident && traits.count(in[b + 2].text) && P(b + 3, "<")) {
                            const size_t e = angle_end(b + 3);
                            const std::string_view impl = in[b + 2].text;
                            if (e && P(e, "::") && I(e + 1, "exec") && impl.size() > 11 &&
                                impl.compare(impl.size() - 5, 5, "_impl") == 0) {
                                for (size_t k = i; k < h; ++k) out.push_back(in[k]);
                                bool trait_ret = false;
                                for (size_t k = h; k < n; ++k)
                                    if (in[k].kind == Token::Ident && traits.count(in[k].text)) trait_ret = true;
                                if (trait_ret) {
                                    Token a = in[n];
                                    a.text = "auto";
                                    out.push_back(a);
                                } else {
                                    for (size_t k = h; k < n; ++k) out.push_back(in[k]);
                                }
                                for (size_t k = n; k <= b + 1; ++k) out.push_back(in[k]);
                                Token m = in[b + 2], cc = in[e], f = in[b + 2];
                                m.text = "metal";
                                f.text = impl.substr(6, impl.size() - 11);
                                out.push_back(m);
                                out.push_back(cc);
                                out.push_back(f);
                                ++depth;    // the body's '{' was copied above
                                i = e + 1;  // continue after `exec`, at its argument list
                                continue;
                            }
                        }
                    }
                }
            }
            if (P(i, "{")) ++depth;
            else if (P(i, "}")) --depth;
            out.push_back(in[i]);
        }
        return out;
    }

    // `metal::array<T, N> name` (ANGLE writes it through its `ANGLE_tensor` macro, for uniform arrays and
    // arrayed varyings) is laid out like the C array `T name[N]`: the declaration is rewritten to that form,
    // which the rest of the compiler already handles. Only declarations are rewritten: a type followed by a name.
    // `array<array<T, N>, M> name` is `T name[M][N]`, `array<T, N> name[K]` is `T name[K][N]`.
    static std::vector<Token> lower_metal_array_decls(const std::vector<Token>& in) {
        auto punct = [&](size_t k, const char* t) {
            return k < in.size() && in[k].kind == Token::Punct && in[k].text == t;
        };
        struct ArrayType { size_t type, comma, close; };  // `array<T, N>`: where T begins, the comma, the '>'
        auto array_type = [&](size_t a, ArrayType& r) {
            if (a < in.size() && in[a].kind == Token::Ident && in[a].text == "metal" && punct(a + 1, "::")) a += 2;
            if (a >= in.size() || in[a].kind != Token::Ident || in[a].text != "array" || !punct(a + 1, "<")) return false;
            r = {a + 2, 0, 0};
            int depth = 0;
            for (size_t j = a + 2; j < in.size(); ++j) {
                if (in[j].kind != Token::Punct) continue;
                const std::string_view t = in[j].text;
                if (t == "<" || t == "(") ++depth;
                else if (t == ")") --depth;
                else if (t == ">" && depth > 0) --depth;
                else if (t == "," && depth == 0 && !r.comma) r.comma = j;
                else if (t == ">" && depth == 0) { r.close = j; break; }
                else if (t == ";" || t == "{" || t == "}") break;
            }
            return r.comma && r.close;
        };
        std::vector<Token> out;
        out.reserve(in.size());
        for (size_t i = 0; i < in.size(); ++i) {
            std::vector<ArrayType> arrays(1);  // the outermost first
            if (array_type(i, arrays[0])) {
                for (ArrayType inner; array_type(arrays.back().type, inner) && inner.close + 1 == arrays.back().comma;) arrays.push_back(inner);
                // `constant array<T, N>& name` (SPIRV-Cross hands resource arrays to helpers by reference) is
                // `constant T name[N]`, the form C arrays already take; `thread array<T, N>& name` is `thread T (&name)[N]`.
                const size_t close = arrays[0].close;
                size_t name_at = close + 1;
                const bool ref = punct(name_at, "&");
                if (ref) ++name_at;
                if (name_at < in.size() && in[name_at].kind == Token::Ident) {
                    const auto put = [&](const char* text) {
                        Token t = in[close];
                        t.text = text;
                        out.push_back(t);
                    };
                    bool thread = false;
                    for (size_t k = out.size(); ref && k > 0 && out[k - 1].kind == Token::Ident && is_qualifier(out[k - 1].text); --k) {
                        thread = thread || out[k - 1].text == "thread";
                    }
                    for (size_t k = arrays.back().type; k < arrays.back().comma; ++k) out.push_back(in[k]);
                    if (thread) put("(");
                    if (thread) put("&");
                    out.push_back(in[name_at]);
                    if (thread) put(")");
                    i = name_at;
                    while (punct(i + 1, "[") && !punct(i + 2, "[")) {  // the name's own bounds are the outer ones
                        int depth = 0;
                        do {
                            ++i;
                            depth += punct(i, "[") ? 1 : punct(i, "]") ? -1 : 0;
                            out.push_back(in[i]);
                        } while (depth > 0 && i + 1 < in.size());
                    }
                    for (const ArrayType& t : arrays) {
                        put("[");
                        for (size_t k = t.comma + 1; k < t.close; ++k) out.push_back(in[k]);
                        put("]");
                    }
                    continue;
                }
            }
            out.push_back(in[i]);
        }
        return out;
    }

    void run() {
        while (!at_end()) {
            if (is_ident("using") && !peek_is(2, "=")) {  // using namespace metal;
                next();
                if (!is_ident("namespace")) {
                    // `using metal::insert_bits;` (Civilization VI 1.4.6, inside its namespace): names are found
                    // without the qualifier anyway.
                    while (!at_end() && !is(";")) next();
                    expect(";");
                    continue;
                }
                expect_ident("namespace");
                ident();
                while (accept("::")) ident();  // using namespace metal::raytracing;
                expect(";");
                continue;
            }
            if (accept(";")) continue;
            // `namespace aspyr { ... }` (Civilization VI 1.4.6's MSL wraps its helpers in one): the declarations
            // inside are file-scope ones, and `aspyr::name` in a type or an expression is `name`. Names are not
            // kept apart per namespace: two namespaces declaring the same name are refused as a redefinition later.
            if (is_ident("namespace") && peek(1).kind == Token::Ident && peek_is(2, "{")) {
                next();
                namespaces_.insert(ident());
                expect("{");
                ++namespace_depth_;
                continue;
            }
            if (namespace_depth_ > 0 && accept("}")) {
                --namespace_depth_;
                continue;
            }
            if (is_ident("struct") && peek(1).kind == Token::Ident && (peek_is(2, "{") || peek_is(2, ";") || peek(1).text == "alignas")) {
                parse_struct();
                continue;
            }
            if (is_ident("template") && peek_is(1, "<")) {
                // `template <typename T, ...> T f(...) { ... }`: a function template (helper functions only); the
                // compiler instantiates it per call with the types deduced from the arguments.
                const SrcLoc tl = cur().loc;
                next();
                expect("<");
                if (accept(">")) {
                    // `template<> bool f(bool x) { ... }`: f for these types. A function of its own among those of the
                    // name: one that takes the arguments' types exactly is preferred to a template.
                    const size_t before = prog_.functions.size();
                    if (!is_ident("struct")) parse_global();
                    if (prog_.functions.size() != before + 1) throw ParseError{tl, "template<> must declare a helper function"};
                    continue;
                }
                std::vector<std::string> tparams, vparams, aparams;
                std::vector<std::pair<std::string, bool>> order;
                std::string pack;
                for (;;) {
                    if (!pack.empty()) error("a template parameter pack must be the last parameter");
                    if (is_ident("typename") || is_ident("class")) {
                        next();
                        if (accept("...")) {
                            pack = ident();
                        } else {
                            // `typename E = typename enable_if<is_integral<T>::value>::type`: SPIRV-Cross's
                            // constrained helper templates. The defaulted parameter only constrains overload
                            // resolution and is never named at the call site, so it is not a parameter to deduce.
                            const std::string tn = is("=") ? std::string() : ident();  // `typename = enable_if_t<...>`
                            if (accept("=")) {
                                skip_template_default();
                            } else {
                                tparams.push_back(tn);
                                order.push_back({tparams.back(), true});
                            }
                        }
                    } else if (is_ident("access") && peek(1).kind == Token::Ident) {
                        next();  // `template<typename T, access a> struct ...`: struct templates only
                        aparams.push_back(ident());
                    } else if (is_ident("int") || is_ident("uint") || is_ident("short") || is_ident("ushort") ||
                               is_ident("uchar") || is_ident("char") || is_ident("ulong") || is_ident("long") ||
                               is_ident("size_t") || is_ident("ptrdiff_t") || is_ident("int64_t") ||
                               is_ident("uint64_t") || is_ident("bool")) {
                        next();  // `template <int N>`, `template <size_t Num>`: an integer parameter
                        vparams.push_back(ident());
                        order.push_back({vparams.back(), false});
                        if (accept("=")) skip_template_default();
                    } else {
                        error("only type and integer template parameters are supported");
                    }
                    if (!accept(",")) break;
                }
                expect(">");
                if (is_ident("struct")) {
                    if (!pack.empty()) error("a parameter pack of a struct template is not supported");
                    if (vparams.empty() && has_constructor()) {
                        parse_texture_wrapper(tl, tparams, aparams);
                    } else {
                        if (!aparams.empty()) error("access parameters are supported for texture wrappers only");
                        parse_struct(order);
                    }
                    continue;
                }
                if (!aparams.empty()) throw ParseError{tl, "access template parameters are supported for structs only"};
                std::vector<std::string> type_names = tparams;
                if (!pack.empty()) type_names.push_back(pack);
                for (const auto& n : type_names) struct_names_.insert(n);
                const size_t nfn = prog_.functions.size();
                parse_global();
                for (const auto& n : type_names) struct_names_.erase(n);
                if (prog_.functions.size() != nfn + 1 || !prog_.functions.back().qualifier.empty()) {
                    throw ParseError{tl, "a template must declare a helper function"};
                }
                template_fns_.insert(prog_.functions.back().name);
                prog_.functions.back().torder = std::move(order);
                prog_.functions.back().tparams = std::move(tparams);
                prog_.functions.back().vparams = std::move(vparams);
                continue;
            }
            if (is_ident("typedef") || is_ident("template") || is_ident("namespace") || is_ident("enum") ||
                is_ident("class") || is_ident("union")) {
                throw ParseError{cur().loc, "'" + std::string(cur().text) + "' declarations are not supported"};
            }
            parse_global();
        }
    }

private:
    std::vector<Token> toks_;  // own copy: the constructor filters the stream (ANGLE environments, attributes)
    Program& prog_;
    size_t pos_ = 0;
    unsigned nesting_ = 0;
    struct Nested {  // one level of statement(), assignment() or unary()
        Parser& p;
        explicit Nested(Parser& parser) : p(parser) { p.check_nesting(++p.nesting_); }
        ~Nested() { --p.nesting_; }
    };
    std::set<std::string, std::less<>> struct_names_;
    std::set<std::string, std::less<>> template_fns_;  // function templates so far: `f<T>(x)` names their parameters
    std::set<std::string, std::less<>> namespaces_;  // the source's own namespaces (their prefix is dropped)
    int namespace_depth_ = 0;

    // `ns::` of one of the source's namespaces at the cursor: skipped.
    void skip_own_namespace_prefix() {
        while (cur().kind == Token::Ident && namespaces_.count(cur().text) && peek_is(1, "::")) {
            next();
            next();
        }
    }

    const Token& cur() const { return toks_[pos_]; }
    const Token& peek(size_t k) const { return toks_[std::min(pos_ + k, toks_.size() - 1)]; }
    bool peek_is(size_t k, std::string_view p) const {
        const Token& t = peek(k);
        return t.kind == Token::Punct && t.text == p;
    }
    bool at_end() const { return cur().kind == Token::End; }
    void next() {
        if (!at_end()) ++pos_;
    }
    bool is(std::string_view p) const { return cur().kind == Token::Punct && cur().text == p; }
    bool is_ident(std::string_view s) const { return cur().kind == Token::Ident && cur().text == s; }
    bool accept(std::string_view p) {
        if (is(p)) {
            next();
            return true;
        }
        return false;
    }
    [[noreturn]] void error(const std::string& m) const { throw ParseError{cur().loc, m}; }
    void check_nesting(unsigned n) const { if (n > kMaxNesting) error("nested too deeply"); }
    void expect(const char* p) {
        if (!accept(p)) {
            error(std::string("expected '") + p + "', found '" + std::string(at_end() ? "end of file" : cur().text) +
                  "'");
        }
    }
    void expect_ident(const char* s) {
        if (!is_ident(s)) error(std::string("expected '") + s + "'");
        next();
    }
    std::string ident() {
        if (cur().kind != Token::Ident) error("expected an identifier, found '" + std::string(cur().text) + "'");
        std::string s(cur().text);
        next();
        return s;
    }

    Name name() {
        if (cur().kind != Token::Ident) error("expected an identifier, found '" + std::string(cur().text) + "'");
        const Name n = prog_.names(cur().text);
        next();
        return n;
    }

    // The struct at the cursor (`struct S { ... }`) declares a constructor `S(`.
    bool has_constructor() const {
        const std::string_view name = peek(1).text;
        int depth = 0;
        for (size_t k = pos_ + 2; k + 1 < toks_.size(); ++k) {
            const Token& t = toks_[k];
            if (t.kind == Token::Punct && t.text == "{") ++depth;
            if (t.kind == Token::Punct && t.text == "}" && --depth <= 0) return false;
            if (depth == 1 && t.kind == Token::Ident && t.text == name && toks_[k + 1].kind == Token::Punct &&
                toks_[k + 1].text == "(") {
                return true;
            }
        }
        return false;
    }

    // `>>` at the cursor closes two template argument lists: two tokens from here on.
    void split_shift_right() {
        toks_[pos_].text = ">";
        Token second = toks_[pos_];
        ++second.loc.col;
        toks_.insert(toks_.begin() + static_cast<std::ptrdiff_t>(pos_) + 1, std::move(second));
    }

    bool is_type_name(std::string_view n) const { return is_builtin_type_name(n) || struct_names_.count(n) != 0; }

    // `mesh` k tokens on: the type template of a mesh function's output, which is also a likely name of a variable.
    bool names_mesh(size_t k) const { return peek(k).text == "mesh" && struct_names_.count("mesh") == 0; }

    // A declaration starts here: qualifiers, or a type name followed by a declarator / template / & / *.
    bool is_decl_start() const {
        if (cur().kind != Token::Ident) return false;
        if (is_qualifier(cur().text)) return true;
        size_t k = 0;  // past `metal::` (metal::float4 v = ...;) and `ns::` of the source's own namespaces
        if (peek(0).kind == Token::Ident && peek(0).text == "metal" && peek_is(1, "::")) k = 2;
        while (peek(k).kind == Token::Ident && namespaces_.count(peek(k).text) && peek_is(k + 1, "::")) k += 2;
        if (peek(k).kind != Token::Ident || !is_type_name(peek(k).text)) return false;
        const Token& n = peek(k + 1);
        if (names_mesh(k)) return n.kind == Token::Punct && n.text == "<";  // also a likely name of a variable
        return n.kind == Token::Ident || (n.kind == Token::Punct && (n.text == "<" || n.text == "&" || n.text == "*"));
    }

    TypeRef parse_type() {
        TypeRef t;
        t.loc = cur().loc;
        for (;;) {
            if (cur().kind != Token::Ident || !is_qualifier(cur().text)) break;
            const std::string_view q = cur().text;
            next();
            if (q == "const") {
                t.is_const = true;
            } else if (q == "constexpr") {
                t.is_constexpr = true;
                t.is_const = true;
            } else if (q == "static") {
                t.is_static = true;
            } else if (q == "volatile" || q == "inline") {
                // no meaning for the generated code
            } else {
                if (!t.addrspace.empty() && t.addrspace != q) error("two address spaces in one type");
                t.addrspace = q;
            }
        }
        if (is_ident("struct")) next();  // `struct Foo x` (C style)
        if (is_ident("unsigned") || is_ident("signed")) error("'" + std::string(cur().text) + "' types are not supported");
        if (is_ident("metal") && peek_is(1, "::")) {  // metal::float4
            next();
            next();
        }
        skip_own_namespace_prefix();
        t.loc = cur().loc;
        t.name = ident();
        if (!is_type_name(t.name)) {
            if (is_raytracing_name(t.name)) {
                throw ParseError{t.loc, "ray tracing is not supported in Metal source ('" + t.name + "')"};
            }
            throw ParseError{t.loc, "unknown type '" + t.name + "'"};
        }
        if (is("<")) {
            next();
            int depth = 0;
            std::string arg;
            for (;;) {
                if (at_end()) error("unterminated template argument list");
                if (is(">>")) split_shift_right();
                if (depth == 0 && (is(",") || is(">"))) {
                    t.targs.push_back(arg);
                    arg.clear();
                    if (accept(",")) continue;
                    next();
                    break;
                }
                if (is("<")) ++depth;
                if (is(">")) --depth;
                arg += cur().text;
                next();
            }
        }
        for (;;) {
            if (is_ident("const")) {
                t.is_const = true;
                next();
            } else if (cur().kind == Token::Ident &&
                       (cur().text == "constant" || cur().text == "device" || cur().text == "thread" ||
                        cur().text == "threadgroup" || cur().text == "object_data")) {
                t.addrspace = cur().text;
                next();
            } else {
                break;
            }
        }
        if (accept("&")) {
            t.is_ref = true;
        } else if (accept("*")) {
            t.is_ptr = true;
            if (is_ident("const")) next();
        }
        return t;
    }

    std::vector<Attr> parse_attrs() {
        std::vector<Attr> out;
        while (is("[") && peek_is(1, "[")) {
            next();
            next();
            for (;;) {
                Attr a;
                a.loc = cur().loc;
                a.name = ident();
                while (accept("::")) a.name += "::" + ident();  // [[clang::optnone]] and the like
                if (accept("(")) {
                    if (!is(")")) {
                        for (;;) {
                            a.args.push_back(assignment());
                            if (!accept(",")) break;
                        }
                    }
                    expect(")");
                }
                out.push_back(std::move(a));
                if (!accept(",")) break;
            }
            expect("]");
            expect("]");
        }
        return out;
    }

    // `T& operator[](size_t pos) const { return member[pos]; }` in one address space or another, the cursor at
    // `operator`: which member it indexes. "" for another body, which method() then reads (the cursor stays).
    std::string index_operator() {
        const size_t start = pos_;
        next();
        if (!is("[")) error("only operator[] is supported in a struct");
        next();
        expect("]");
        expect("(");
        parse_type();
        const std::string pos = ident();
        expect(")");
        while (cur().kind == Token::Ident && is_qualifier(cur().text)) next();
        if (is("{") && peek(1).text == "return" && peek(2).kind == Token::Ident && peek_is(3, "[") &&
            peek(4).kind == Token::Ident && peek(4).text == pos && peek_is(5, "]") && peek_is(6, ";") && peek_is(7, "}")) {
            std::string member(peek(2).text);
            for (int k = 0; k < 8; ++k) next();
            return member;
        }
        pos_ = start;
        return "";
    }

    // A member function, the cursor at its name or at `operator`: `T operator[](uint i) const thread { ... }`,
    // `uint size() const { ... }`. The compiler inlines it with the object's members in scope (Compiler::inline_method).
    void method(StructDecl& s, const TypeRef& ret) {
        FunctionDecl f;
        f.loc = cur().loc;
        f.ret = ret;
        if (ret.is_static) error("static member functions are not supported");
        const bool op = is_ident("operator");
        if (op) {
            next();
            expect("[");
            expect("]");
            toks_[--pos_].kind = Token::Ident;  // the name parse_function_rest reads
            toks_[pos_].text = "operator[]";
        }
        parse_function_rest(f, /*method=*/true);
        if (op && f.params.size() != 1) throw ParseError{f.loc, "operator[] takes one argument"};
        // The same function for other address spaces of the object: the first is enough if it can write.
        for (FunctionDecl& g : s.methods) {
            if (g.name != f.name || g.params.size() != f.params.size()) continue;
            if (f.ret.is_ref && !f.ret.is_const && (!g.ret.is_ref || g.ret.is_const)) g = std::move(f);
            return;
        }
        s.methods.push_back(std::move(f));
    }

    // Tokens of a template parameter's default (`= typename enable_if<...>::type`, `= 4`) up to the next
    // top-level `,` or the closing `>` of the template's parameter list.
    void skip_template_default() {
        int angles = 0, parens = 0;  // inside ( ) and [ ] a `<` or `>` compares: `enable_if_t<(N > 2)>`
        while (!at_end()) {
            if (parens == 0 && is(">>")) split_shift_right();
            if (is("(") || is("[")) {
                ++parens;
            } else if (is(")") || is("]")) {
                if (parens == 0) return;
                --parens;
            } else if (parens == 0 && is("<")) {
                ++angles;
            } else if (parens == 0 && is(">")) {
                if (angles-- == 0) return;
            } else if (parens == 0 && angles == 0 && is(",")) {
                return;
            }
            next();
        }
    }

    // `alignas(16)`, if there is one here: its number.
    ExprP alignment() {
        if (!is_ident("alignas") || !peek_is(1, "(")) return ExprP();
        next();
        next();
        const ExprP n = ternary();
        expect(")");
        return n;
    }

    void parse_struct(const std::vector<std::pair<std::string, bool>>& tmpl = {}) {
        StructDecl s;
        s.loc = cur().loc;
        s.tmpl = tmpl;
        next();  // struct
        s.align = alignment();
        s.name = ident();
        struct_names_.insert(s.name);
        if (accept(";")) return;  // forward declaration
        std::vector<std::string> added;
        for (const auto& [n, is_type] : tmpl) {
            if (is_type && struct_names_.insert(n).second) added.push_back(n);
        }
        expect("{");
        while (!accept("}")) {
            if (at_end()) error("unterminated struct " + s.name);
            const ExprP align = alignment();
            TypeRef t = parse_type();
            if (is_ident("operator")) {
                const std::string m = index_operator();
                if (m.empty()) {
                    method(s, t);
                    accept(";");
                    continue;
                }
                if (!s.index_member.empty() && s.index_member != m) error("two operators [] of different members");
                s.index_member = m;
                continue;
            }
            if (cur().kind == Token::Ident && peek_is(1, "(")) {
                method(s, t);
                accept(";");
                continue;
            }
            for (;;) {
                StructMember m;
                m.loc = cur().loc;
                m.type = t;
                m.align = align;
                m.name = ident();
                // The bounds before or after the attribute: `float d [[clip_distance]] [2];` (Civilization VI).
                array_bounds(m.bounds);
                m.attrs = parse_attrs();
                array_bounds(m.bounds);
                s.members.push_back(std::move(m));
                if (!accept(",")) break;
            }
            expect(";");
        }
        expect(";");
        for (const auto& n : added) struct_names_.erase(n);
        prog_.structs.push_back(std::move(s));
    }

    void parse_global() {
        std::vector<Attr> lead = parse_attrs();
        // `[[mesh]] void f(...)`; Metal 3 and later take [[vertex]], [[fragment]] and [[kernel]] too.
        const auto stage = std::find_if(lead.begin(), lead.end(), [](const Attr& a) { return a.args.empty() && is_stage(a.name); });
        const bool word = cur().kind == Token::Ident && cur().text != "mesh" && cur().text != "object" && is_stage(cur().text);
        if (word || stage != lead.end()) {
            FunctionDecl f;
            f.loc = cur().loc;
            f.qualifier = word ? std::string(cur().text) : stage->name;
            if (stage != lead.end()) lead.erase(stage);
            f.attrs = std::move(lead);
            if (word) next();
            for (Attr& a : parse_attrs()) f.attrs.push_back(std::move(a));  // `fragment [[early_fragment_tests]] T f(...)`
            f.ret = parse_type();
            parse_function_rest(f);
            return;
        }
        // [[clang::optnone]], [[clang::noinline]], [[gnu::always_inline]], [[maybe_unused]]: about the optimizer or the
        // compiler's warnings, nothing in what the function computes.
        for (const Attr& a : lead) {
            if (a.name.rfind("clang::", 0) != 0 && a.name.rfind("gnu::", 0) != 0 && a.name != "maybe_unused" &&
                a.name != "nodiscard" && a.name != "noinline") {
                throw ParseError{a.loc, "attribute [[" + a.name + "]] is not supported before a declaration"};
            }
        }
        TypeRef t = parse_type();
        // Function: `T name(` followed by a parameter type or ')'.
        if (cur().kind == Token::Ident && peek_is(1, "(")) {
            const Token& a = peek(2);
            const bool params = (a.kind == Token::Punct && a.text == ")") ||
                                (a.kind == Token::Ident && (is_qualifier(a.text) || is_type_name(a.text) ||
                                                            a.text == "struct" ||
                                                            (a.text == "metal" && peek_is(3, "::"))));
            if (params && t.name != "sampler") {
                FunctionDecl f;
                f.loc = t.loc;
                f.ret = t;
                parse_function_rest(f);
                return;
            }
        }
        const StmtP st(prog_.arena.make<Stmt>());
        st->kind = Stmt::Decl;
        st->loc = t.loc;
        st->type = t;
        parse_declarators(*st);
        expect(";");
        prog_.globals.push_back(std::move(st));
    }

    // `[N][M]`, if there is one here; `[[` opens an attribute. Only the first may be empty.
    void array_bounds(std::vector<ExprP>& out) {
        while (is("[") && !peek_is(1, "[")) {
            next();
            if (is("]") && !out.empty()) error("only the first bound of an array may be left out");
            out.push_back(is("]") ? ExprP() : ternary());
            expect("]");
        }
    }

    // `[N]` after an array parameter's name: the parameter becomes a pointer, with `[N][M]` one to arrays of M. Without an
    // address space it can only be a variable of the caller's: `float4 x[5]` is then read as `thread float4 (&x)[5]`.
    void param_array_bounds(Param& p) {
        if (p.type.is_ptr || p.type.is_ref) error("array parameters of pointers or references are not supported");
        if (p.type.addrspace.empty() || p.type.addrspace == "thread") {
            p.type.is_ref = true;
            array_bounds(p.bounds);
            if (!p.bounds[0]) error("an array parameter without a size is supported for device / constant / threadgroup buffers only");
            return;
        }
        next();
        int depth = 1;
        while (depth > 0) {
            if (cur().kind == Token::End) error("unterminated array bound");
            if (is("[")) ++depth;
            else if (is("]")) --depth;
            next();
        }
        p.type.is_ptr = true;
        array_bounds(p.bounds);
        if (!p.bounds.empty() && !p.bounds[0]) error("only the first bound of an array may be left out");
    }

    void parse_texture_wrapper(SrcLoc tl, const std::vector<std::string>& tparams,
                               const std::vector<std::string>& aparams) {
        TextureWrapperDecl w;
        w.loc = tl;
        w.tparams = tparams;
        next();  // struct
        w.name = ident();
        expect("{");
        std::set<std::string> added;
        auto add_name = [&](const std::string& n) {
            if (struct_names_.insert(n).second) added.insert(n);
        };
        for (const auto& n : tparams) add_name(n);
        std::map<std::string, TypeRef> typedefs;
        // A typedef name becomes its type (qualifiers of the use kept); an access parameter becomes access::read.
        auto expand = [&](TypeRef t) {
            if (auto it = typedefs.find(t.name); it != typedefs.end()) {
                const TypeRef& d = it->second;
                t.name = d.name;
                t.targs = d.targs;
            }
            for (auto& a : t.targs) {
                if (std::find(aparams.begin(), aparams.end(), a) != aparams.end()) a = "access::read";
            }
            return t;
        };
        bool have_ctor = false;
        std::string ctor_member;
        SrcLoc ctor_loc;
        while (!accept("}")) {
            if (at_end()) error("unterminated struct " + w.name);
            if (is_ident("typedef")) {
                next();
                TypeRef t = parse_type();
                const std::string n = ident();
                expect(";");
                typedefs[n] = t;
                add_name(n);
                continue;
            }
            if (is_ident(w.name) && peek_is(1, "(")) {
                // The constructor: exactly `S(TY t) : member(t) {}`.
                ctor_loc = cur().loc;
                next();
                expect("(");
                parse_type();
                const std::string pn = ident();
                expect(")");
                expect(":");
                ctor_member = ident();
                expect("(");
                if (ident() != pn) throw ParseError{ctor_loc, "the constructor of " + w.name + " must only store its argument"};
                expect(")");
                expect("{");
                expect("}");
                have_ctor = true;
                continue;
            }
            if (is_ident("METAL_FUNC")) next();  // Metal's `inline __attribute__((always_inline))`
            const TypeRef t = parse_type();
            if (cur().kind == Token::Ident && peek_is(1, "(")) {
                FunctionDecl f;
                f.loc = t.loc;
                f.ret = expand(t);
                parse_function_rest(f, /*method=*/true);
                for (auto& p : f.params) p.type = expand(p.type);
                f.tparams = tparams;
                w.methods.push_back(std::move(f));
                continue;
            }
            if (!w.member.empty()) error(w.name + ": a struct template may hold one texture only");
            w.member_type = expand(t);
            w.member = ident();
            expect(";");
        }
        expect(";");
        for (const auto& n : added) struct_names_.erase(n);
        if (w.member.empty() || !have_ctor || ctor_member != w.member) {
            throw ParseError{tl, "struct template " + w.name + " must hold one texture and a constructor that stores it"};
        }
        for (auto& f : w.methods) {
            Param self;
            self.loc = f.loc;
            self.type = w.member_type;
            self.name = w.member;
            f.params.insert(f.params.begin(), std::move(self));
        }
        struct_names_.insert(w.name);
        prog_.wrappers.push_back(std::move(w));
    }

    void parse_function_rest(FunctionDecl& f, bool method = false) {
        f.name = ident();
        expect("(");
        if (!is(")")) {
            if (is_ident("void") && peek_is(1, ")")) {
                next();
            } else {
                for (;;) {
                    Param p;
                    p.loc = cur().loc;
                    p.type = parse_type();
                    p.is_pack = accept("...");
                    if (is("(") && peek_is(1, "&") && peek_is(3, ")") && peek_is(4, "[") && !p.type.is_ref && !p.type.is_ptr) {
                        next();
                        next();
                        p.type.is_ref = true;
                        p.name = ident();
                        expect(")");
                        array_bounds(p.bounds);
                        p.attrs = parse_attrs();
                        f.params.push_back(std::move(p));
                        if (!accept(",")) break;
                        continue;
                    }
                    p.name = ident();
                    if (p.is_pack && !is(")")) error("a parameter pack must be the last parameter");
                    // An array parameter is a pointer to its first element, as in C++: `constant float4 cb[2]`.
                    // Civilization VI 1.4.6's MSL puts the attribute between the name and the bound:
                    // `const constant float4 CB0_cb0 [[ buffer(0) ]] [2]` (C++ allows both places). The bound is
                    // skipped: Metal does not check it either. Only for an address-space type (a buffer argument).
                    const bool array_first = is("[") && !peek_is(1, "[");
                    if (array_first) param_array_bounds(p);
                    p.attrs = parse_attrs();
                    if (!array_first && is("[") && !peek_is(1, "[")) param_array_bounds(p);
                    f.params.push_back(std::move(p));
                    if (!accept(",")) break;
                }
            }
        }
        expect(")");
        if (method) {
            while (cur().kind == Token::Ident && is_qualifier(cur().text)) next();  // const, and the object's address space
            if (!is("{")) error("expected the body of " + f.name);
            f.body = block();
            return;
        }
        for (auto& a : parse_attrs()) f.attrs.push_back(std::move(a));
        if (accept(";")) {
            prog_.functions.push_back(std::move(f));
            return;
        }
        if (!is("{")) error("expected a function body");
        f.body = block();
        prog_.functions.push_back(std::move(f));
    }

    void parse_declarators(Stmt& st) {
        for (;;) {
            Declarator d;
            d.loc = cur().loc;
            d.name = ident();
            array_bounds(d.bounds);
            d.attrs = parse_attrs();
            if (accept("=")) {
                d.init = is("{") ? init_list() : assignment();
            } else if (is("(")) {
                next();
                d.has_ctor = true;
                if (!is(")")) {
                    for (;;) {
                        d.ctor_args.push_back(assignment());
                        if (!accept(",")) break;
                    }
                }
                expect(")");
            } else if (is("{")) {
                d.init = init_list();
            }
            st.decls.push_back(std::move(d));
            if (!accept(",")) break;
        }
    }

    ExprP init_list() {
        auto e = make(Expr::InitList, cur().loc);
        expect("{");
        while (!is("}")) {
            Name designator;
            if (is(".") && peek(1).kind == Token::Ident && peek_is(2, "=")) {  // `.member = value`
                designator = prog_.names(peek(1).text);
                next();
                next();
                next();
            }
            e->kids.push_back(is("{") ? init_list() : assignment());
            e->kids.back()->designator = designator;
            if (!accept(",")) break;
        }
        expect("}");
        return e;
    }

    StmtP block() {
        const StmtP s(prog_.arena.make<Stmt>());
        s->kind = Stmt::Block;
        s->loc = cur().loc;
        expect("{");
        while (!accept("}")) {
            if (at_end()) throw ParseError{s->loc, "unterminated block"};
            s->body.push_back(statement());
        }
        return s;
    }

    StmtP statement() {
        const Nested level(*this);
        const StmtP s(prog_.arena.make<Stmt>());
        s->loc = cur().loc;
        if (is("{")) return block();
        if (accept(";")) {
            s->kind = Stmt::Empty;
            return s;
        }
        if (cur().kind == Token::Ident) {
            const std::string_view k = cur().text;
            if (k == "if") {
                next();
                s->kind = Stmt::If;
                expect("(");
                s->cond = expression();
                expect(")");
                s->body.push_back(statement());
                if (is_ident("else")) {
                    next();
                    s->body.push_back(statement());
                }
                return s;
            }
            if (k == "while") {
                next();
                s->kind = Stmt::While;
                expect("(");
                s->cond = expression();
                expect(")");
                s->body.push_back(statement());
                return s;
            }
            if (k == "do") {
                next();
                s->kind = Stmt::DoWhile;
                s->body.push_back(statement());
                expect_ident("while");
                expect("(");
                s->cond = expression();
                expect(")");
                expect(";");
                return s;
            }
            if (k == "for") {
                next();
                s->kind = Stmt::For;
                expect("(");
                if (!accept(";")) {
                    if (is_decl_start()) {
                        const StmtP d(prog_.arena.make<Stmt>());
                        d->kind = Stmt::Decl;
                        d->loc = cur().loc;
                        d->type = parse_type();
                        parse_declarators(*d);
                        s->init = std::move(d);
                    } else {
                        const StmtP d(prog_.arena.make<Stmt>());
                        d->kind = Stmt::ExprS;
                        d->loc = cur().loc;
                        d->expr = expression();
                        s->init = std::move(d);
                    }
                    expect(";");
                }
                if (!is(";")) s->cond = expression();
                expect(";");
                if (!is(")")) s->expr = expression();
                expect(")");
                s->body.push_back(statement());
                return s;
            }
            if (k == "switch") {
                next();
                s->kind = Stmt::Switch;
                expect("(");
                s->cond = expression();
                expect(")");
                s->body.push_back(statement());
                return s;
            }
            if (k == "case") {
                next();
                s->kind = Stmt::Case;
                s->expr = ternary();
                expect(":");
                return s;
            }
            if (k == "default" && peek_is(1, ":")) {
                next();
                next();
                s->kind = Stmt::Default;
                return s;
            }
            if (k == "break" || k == "continue") {
                next();
                s->kind = k == "break" ? Stmt::Break : Stmt::Continue;
                expect(";");
                return s;
            }
            if (k == "return") {
                next();
                s->kind = Stmt::Return;
                if (!is(";")) s->expr = expression();
                expect(";");
                return s;
            }
            if (k == "goto" || k == "asm") error("'" + std::string(k) + "' is not supported");
            if (is_decl_start()) {
                s->kind = Stmt::Decl;
                s->type = parse_type();
                parse_declarators(*s);
                expect(";");
                return s;
            }
        }
        s->kind = Stmt::ExprS;
        s->expr = expression();
        expect(";");
        return s;
    }

    // ---- expressions ----
    const TypeRef* type_node() { return prog_.arena.make<TypeRef>(parse_type()); }
    ExprP make(Expr::Kind k, SrcLoc loc) {
        ExprP e(prog_.arena.make<Expr>(prog_.arena));
        e->kind = k;
        e->loc = loc;
        return e;
    }

    ExprP expression() {
        ExprP e = assignment();
        while (is(",")) {  // `for (...; i++, j += 2)`
            auto c = make(Expr::Comma, cur().loc);
            next();
            c->kids.push_back(std::move(e));
            c->kids.push_back(assignment());
            e = std::move(c);
        }
        return e;
    }

    ExprP assignment() {
        const Nested level(*this);
        ExprP lhs = ternary();
        if (const Token& o = cur(); o.kind != Token::Punct || o.text.back() != '=' || precedence(o) >= 0) return lhs;
        auto e = make(Expr::Assign, cur().loc);
        e->name = prog_.names(cur().text);
        next();
        e->kids.push_back(lhs);
        e->kids.push_back(is("{") ? init_list() : assignment());
        return e;
    }

    ExprP ternary() {
        ExprP c = binary(4);
        if (is("?")) {
            auto e = make(Expr::Ternary, cur().loc);
            next();
            e->kids.push_back(std::move(c));
            e->kids.push_back(assignment());
            expect(":");
            e->kids.push_back(assignment());
            return e;
        }
        return c;
    }

    static int precedence(const Token& t) {
        if (t.kind != Token::Punct) return -1;
        const char c = t.text[0];
        if (t.text.size() == 1) {
            switch (c) {
                case '*':
                case '/':
                case '%': return 13;
                case '+':
                case '-': return 12;
                case '<':
                case '>': return 10;
                case '&': return 8;
                case '^': return 7;
                case '|': return 6;
                default: return -1;
            }
        }
        if (t.text.size() != 2) return -1;
        const char d = t.text[1];
        if (c == '<' || c == '>') return d == c ? 11 : 10;  // << >>, <= >=
        if (d == '=') return c == '=' || c == '!' ? 9 : -1;
        if (d != c) return -1;
        return c == '&' ? 5 : c == '|' ? 4 : -1;
    }

    ExprP binary(int min_prec) {
        ExprP lhs = unary();
        for (unsigned chain = 1;; ++chain) {
            const int p = precedence(cur());
            if (p < min_prec) return lhs;
            check_nesting(chain);
            auto e = make(Expr::Binary, cur().loc);
            e->name = prog_.names(cur().text);
            next();
            ExprP rhs = binary(p + 1);
            e->kids.push_back(std::move(lhs));
            e->kids.push_back(std::move(rhs));
            lhs = std::move(e);
        }
    }

    // `(` type `)` at the cursor: a C-style cast.
    bool is_cast_start() const {
        if (!is("(")) return false;
        size_t k = 1;
        while (peek(k).kind == Token::Ident && is_qualifier(peek(k).text)) ++k;
        const Token& t = peek(k);
        if (t.kind != Token::Ident || !is_type_name(t.text)) return false;
        const Token& a = peek(k + 1);
        if (names_mesh(k)) return false;
        return a.kind == Token::Punct && (a.text == ")" || a.text == "<" || a.text == "*" || a.text == "&");
    }

    ExprP unary() {
        const Nested level(*this);
        // "*" / "&": dereference and address-of (the compiler accepts them where it knows the shape: HLSLcc's VRR
        // decoder `rasterization_rate_map_decoder m(*(constant rasterization_rate_map_data*)(&buf.vrrData))`).
        if (const Token& o = cur(); o.kind == Token::Punct) {
            const std::string_view op = o.text;
            if (op == "++" || op == "--" || (op.size() == 1 && std::strchr("-+!~*&", op[0]))) {
                auto e = make(Expr::Unary, o.loc);
                e->name = prog_.names(op);
                next();
                e->kids.push_back(unary());
                return e;
            }
        }
        if (is_cast_start()) {
            auto e = make(Expr::Cast, cur().loc);
            next();
            e->type = type_node();
            expect(")");
            e->kids.push_back(is("{") ? init_list() : unary());  // `(T){ ... }`: compound literal
            return e;
        }
        return postfix();
    }

    ExprP postfix() {
        ExprP e = primary();
        for (;;) {
            if (is("(")) {
                auto c = make(Expr::Call, cur().loc);
                next();
                c->kids.push_back(std::move(e));
                if (!is(")")) {
                    for (;;) {
                        c->kids.push_back(assignment());
                        if (is("...")) {  // `f(x, a...)`
                            auto pk = make(Expr::Pack, cur().loc);
                            if (c->kids.back()->kind != Expr::Ident) error("only the name of a parameter pack can be expanded");
                            next();
                            pk->kids.push_back(std::move(c->kids.back()));
                            c->kids.back() = std::move(pk);
                        }
                        if (!accept(",")) break;
                    }
                }
                expect(")");
                e = std::move(c);
            } else if (is("[")) {
                if (peek_is(1, "[")) error("unexpected '[['");
                auto c = make(Expr::Index, cur().loc);
                next();
                c->kids.push_back(std::move(e));
                c->kids.push_back(expression());
                expect("]");
                e = std::move(c);
            } else if (is(".")) {
                auto c = make(Expr::Member, cur().loc);
                next();
                c->name = name();
                c->kids.push_back(std::move(e));
                e = std::move(c);
            } else if (is("->")) {  // p->m is (*p).m
                auto d = make(Expr::Unary, cur().loc);
                d->name = prog_.names("*");
                d->kids.push_back(std::move(e));
                auto c = make(Expr::Member, cur().loc);
                next();
                c->name = name();
                c->kids.push_back(std::move(d));
                e = std::move(c);
            } else if (is("++") || is("--")) {
                auto c = make(Expr::Postfix, cur().loc);
                c->name = prog_.names(cur().text);
                next();
                c->kids.push_back(std::move(e));
                e = std::move(c);
            } else {
                return e;
            }
        }
    }

    ExprP primary() {
        const Token& t = cur();
        if (t.kind == Token::IntLit) {
            auto e = make(Expr::IntLit, t.loc);
            e->int_value = t.int_value;
            e->is_unsigned = t.is_unsigned;
            e->is_long = t.is_long;
            next();
            return e;
        }
        if (t.kind == Token::FloatLit) {
            auto e = make(Expr::FloatLit, t.loc);
            e->float_value = t.float_value;
            e->float_suffix = t.float_suffix;
            next();
            return e;
        }
        if (accept("(")) {
            ExprP e = expression();
            expect(")");
            return e;
        }
        if (is("{")) return init_list();
        if (is("::") && peek(1).kind == Token::Ident) {  // ::fmin: the one outside of the source's (unnamed) namespace
            next();
            ExprP e = primary();
            e->metal = true;
            return e;
        }
        if (t.kind == Token::Ident) {
            if (t.text == "true" || t.text == "false") {
                auto e = make(Expr::BoolLit, t.loc);
                e->int_value = t.text == "true" ? 1 : 0;
                next();
                return e;
            }
            if ((t.text == "as_type" || t.text == "static_cast" || t.text == "reinterpret_cast") && peek_is(1, "<")) {
                // as_type<T>(x): bit reinterpretation; static_cast<T>(x): a conversion like T(x);
                // reinterpret_cast<T *>(p): another view of a pointer (the compiler takes pointer types only: HLSLcc
                // writes `reinterpret_cast<device atomic_uint *>(&buf[i].value[k])` for an Interlocked* call).
                auto e = make(Expr::Cast, t.loc);
                e->name = prog_.names(t.text);
                next();
                expect("<");
                e->type = type_node();
                expect(">");
                expect("(");
                e->kids.push_back(expression());
                expect(")");
                return e;
            }
            if (t.text == "vec" && peek_is(1, "<")) {
                // vec<uint, N>(x): a constructor of a vector type spelt as a template; the callee keeps the type.
                auto e = make(Expr::Ident, t.loc);
                e->name = prog_.names("vec");
                e->type = type_node();
                return e;
            }
            if (peek_is(1, "<") && (template_fns_.count(t.text) || t.text == "make_filled_simdgroup_matrix")) {  // f<S, uint>(...): the callee keeps the arguments
                auto e = make(Expr::Ident, t.loc);
                e->name = prog_.names(t.text);
                const bool fresh = struct_names_.insert(e->name.str()).second;
                e->type = type_node();
                if (fresh) struct_names_.erase(e->name.str());
                return e;
            }
            // `S{...}`, `S<float, 2>{...}`, `S<float, 2>({...})`: a temporary of a struct, written like `(S){...}`.
            if ((struct_names_.count(t.text) && (peek_is(1, "{") || peek_is(1, "<"))) ||
                (is_builtin_type_name(t.text) && peek_is(1, "{"))) {
                auto e = make(Expr::Cast, t.loc);
                e->type = type_node();
                const bool paren = accept("(");
                if (!is("{")) error("expected the { ... } of a " + e->type->name);
                e->kids.push_back(init_list());
                if (paren) expect(")");
                return e;
            }
            if (t.text == "sizeof") {
                auto e = make(Expr::SizeOf, t.loc);
                next();
                if (is_cast_start()) {
                    next();
                    e->type = type_node();
                    expect(")");
                } else {
                    e->kids.push_back(unary());
                }
                return e;
            }
            if (t.text == "this" || t.text == "new" || t.text == "delete") {
                error("'" + std::string(t.text) + "' is not supported");
            }
            if (namespaces_.count(t.text) && peek_is(1, "::")) {  // aspyr::helper(...) -> helper(...)
                skip_own_namespace_prefix();
                return primary();
            }
            if (t.text == "raytracing" && peek_is(1, "::")) {
                error("ray tracing is not supported in Metal source ('raytracing::" + std::string(peek(2).text) + "')");
            }
            auto e = make(Expr::Ident, t.loc);
            e->name = prog_.names(t.text);
            next();
            if (e->name == "metal" && is("::")) {  // metal::fma -> fma
                next();
                e->name = name();
                e->metal = true;
            }
            if (is("::")) {
                e->kind = Expr::Scoped;
                std::string scoped = e->name;
                while (accept("::")) scoped += "::" + ident();
                // precise::clamp(...) / fast::sin(...): the function itself (this compiler has one version of each).
                for (const std::string_view p : {"precise::", "fast::"}) {
                    if (is("(") && scoped.rfind(p, 0) == 0 && scoped.find("::", p.size()) == std::string::npos) {
                        e->kind = Expr::Ident;
                        e->metal = true;
                        scoped.erase(0, p.size());
                        break;
                    }
                }
                e->name = prog_.names(scoped);
            }
            return e;
        }
        error("unexpected '" + std::string(t.kind == Token::End ? "end of file" : t.text) + "'");
    }
};

}  // namespace

bool parse_program(std::vector<Token> toks, Program& out, std::string& err) {
    err.clear();
    out = Program{};
    if (toks.empty()) {
        err = "1:1: empty token stream";
        return false;
    }
    // metal_stdlib's fixed-width typedefs (Unity 6: `constant uint32_t rp_output_remap_mask [[function_constant(1)]]`)
    // are spelt as the types they name, wherever they appear (declarations, casts, constructors).
    static const std::pair<std::string_view, std::string_view> kTypedefs[] = {
        {"uint8_t", "uchar"},  {"int8_t", "char"},  {"uint16_t", "ushort"}, {"int16_t", "short"},
        {"uint32_t", "uint"},  {"int32_t", "int"},  {"uint64_t", "ulong"},  {"int64_t", "long"},
        {"size_t", "ulong"},   {"ptrdiff_t", "long"}};
    // simd_vote, what simd_ballot() returns, is an object around a 64-bit mask that is only made, passed on and cast to its
    // simd_vote::vote_t (SPIRV-Cross's spvSubgroupBallot): both are spelt ulong. Its member functions are not known.
    size_t kept = 0;
    for (size_t i = 0; i < toks.size(); ++i, ++kept) {
        if (kept != i) toks[kept] = toks[i];
        Token& t = toks[kept];
        if (t.kind != Token::Ident) continue;
        if (t.text.size() > 5 && t.text.ends_with("_t")) {
            for (const auto& [from, to] : kTypedefs) {
                if (t.text != from) continue;
                t.text = to;
                break;
            }
        } else if (t.text == "simd_vote") {
            t.text = "ulong";
            if (i + 2 < toks.size() && toks[i + 1].text == "::" && toks[i + 2].text == "vote_t") i += 2;
        }
    }
    toks.resize(kept);
    try {
        Parser p(std::move(toks), out);
        p.run();
    } catch (const ParseError& e) {
        err = std::to_string(e.loc.line) + ":" + std::to_string(e.loc.col) + ": " + e.msg;
        return false;
    }
    return true;
}

}  // namespace machlator::gfx::metal::msl
