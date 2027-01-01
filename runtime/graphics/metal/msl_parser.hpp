// MSL source compiler, step 3: syntax tree of the MSL subset and its parser (tokens from msl_lexer.hpp).
//
// The subset is what shader generators emit for vertex and fragment functions (Unity's HLSLcc first): structs with
// [[attributes]], global constant arrays and constexpr samplers, entry functions with attributed parameters, local
// declarations, expressions with C++ precedence (calls, constructors, swizzles, member / index access, ?:, C-style
// casts), if / else, while, do / while, for, switch / case / default, break / continue / return, blocks. Templates
// appear as texture types (texture2d<float, access::sample>), as `vec<T, N>` and as helper function templates with
// type and integer parameters, a type parameter pack included, and as struct templates whose operator[] indexes a member
// (SPIRV-Cross's spvUnsafeArray). Structs may have member functions. Struct templates with specialisations, alias templates
// and classes with a constructor are resolved in the tokens beforehand (msl_templates.inl). Anything else is a parse error at
// its line:column -- nothing is skipped silently.
// Part of the MSL -> AIR compiler (msl_to_air.hpp).

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "msl_lexer.hpp"
#include "msl_nodes.hpp"

namespace machlator::gfx::metal::msl {

// A type as written: `const constant FGlobals_Type&`, `texture2d<float, access::sample>`, `float4`.
struct TypeRef {
    SrcLoc loc;
    std::string name;
    std::vector<std::string> targs;  // template arguments as text ("float", "access::sample")
    bool is_const = false;
    bool is_constexpr = false;
    bool is_static = false;
    std::string addrspace;           // "constant", "device", "thread", "threadgroup" or ""
    bool is_ref = false;
    bool is_ptr = false;
};

struct Expr;
using ExprP = Ref<Expr>;  // of the Arena of its Program, or of the Compiler that made it

struct Attr {
    SrcLoc loc;
    std::string name;
    std::vector<ExprP> args;
};

struct Expr {
    enum Kind : uint8_t {
        IntLit,     // int_value, is_unsigned, is_long
        FloatLit,   // float_value, float_suffix
        BoolLit,    // int_value 0 / 1
        Ident,      // name
        Scoped,     // name = "a::b" (component::y, filter::linear)
        Member,     // kids[0].name
        Index,      // kids[0][kids[1]]
        Call,       // kids[0] = callee (Ident: function / constructor, Member: method), kids[1..] = arguments
        Unary,      // op kids[0]: "-", "+", "!", "~", "++", "--", "*" (dereference), "&" (address-of) (prefix)
        Postfix,    // kids[0] op: "++", "--"
        Binary,     // kids[0] op kids[1]
        Assign,     // kids[0] op kids[1], op "=", "+=", ...
        Ternary,    // kids[0] ? kids[1] : kids[2]
        InitList,   // { kids... }
        Cast,       // (cast_type) kids[0]; kids[0] an InitList: a temporary, `(T){...}`, `T{...}` or `T({...})`
        Comma,      // kids[0], kids[1]: both evaluated, the second is the value
        Pack,       // kids[0]... : a function parameter pack (an Ident) expanded in an argument list
        SizeOf,     // of cast_type(), or of kids[0], which is not evaluated
    };
    Kind kind = IntLit;
    bool metal = false;  // Ident: written metal::name or ::name, Metal's own function when the source has one of the name too
    bool is_unsigned = false;
    bool is_long = false;
    char float_suffix = 0;
    SrcLoc loc;
    Name name;  // identifier / member / operator
    uint64_t int_value = 0;
    double float_value = 0;
    Refs<Expr> kids;
    Name designator;  // element of an InitList written `.member = value`
    const TypeRef* type = nullptr;  // null: none was written (cast_type() answers an empty one)

    explicit Expr(Arena& a) : kids(a) {}
    const TypeRef& cast_type() const {
        static const TypeRef kNone;
        return type ? *type : kNone;
    }
};
static_assert(std::is_trivially_destructible_v<Expr>);

struct Declarator {
    SrcLoc loc;
    std::string name;
    std::vector<ExprP> bounds;  // N and M of `x[N][M]`; the first null for `x[]` (size from the initializer)
    ExprP init;                 // `= expr` / `= { ... }`
    bool has_ctor = false;
    std::vector<ExprP> ctor_args;  // `sampler s(filter::linear, ...)`
    std::vector<Attr> attrs;
};

struct Stmt;
using StmtP = Ref<Stmt>;

struct Stmt {
    enum Kind : uint8_t { Block, Decl, ExprS, If, While, DoWhile, For, Switch, Case, Default, Break, Continue, Return,
                          Empty };
    Kind kind = Empty;
    SrcLoc loc;
    std::vector<StmtP> body;  // Block: statements; If: then [, else]; loops / Switch: [body]
    ExprP cond;               // If / While / DoWhile / For (may be null: for(;;)) / Switch value
    ExprP expr;               // ExprS / Return (may be null) / Case value / For step (may be null)
    StmtP init;               // For
    TypeRef type;             // Decl
    std::vector<Declarator> decls;
};

struct StructMember {
    SrcLoc loc;
    TypeRef type;
    std::string name;
    std::vector<ExprP> bounds;  // as a Declarator's
    std::vector<Attr> attrs;
    ExprP align;  // `alignas(16) float2 x;`
};

struct Param {
    SrcLoc loc;
    TypeRef type;
    std::string name;
    std::vector<Attr> attrs;
    // `thread T (&x)[N][M]`: a reference to an array (type: a reference to T), and so is `T x[N][M]`, which can be an array
    // of the caller's only. `constant T x[N][M]`: a pointer to its rows, the first bound is not kept (type: a pointer to T).
    std::vector<ExprP> bounds;
    bool is_pack = false;  // `A... a` of a `typename... A` template: every further argument (the last parameter)
};

struct FunctionDecl {
    SrcLoc loc;
    std::string qualifier;  // "vertex", "fragment", "kernel", "mesh", "object" or "" (a helper function)
    TypeRef ret;
    std::string name;
    std::vector<Param> params;
    std::vector<Attr> attrs;  // [[...]] before the qualifier or after the parameter list
    StmtP body;               // null for a prototype
    std::vector<std::string> tparams;  // `template <typename T, ...>`: type parameters (helper functions only)
    std::vector<std::string> vparams;  // `template <int N>`: integer value parameters, deduced from the lane count
                                       // of a `vec<T, N>` argument (HLSLcc's bitFieldInsert / bitFieldExtract*)
    std::vector<std::pair<std::string, bool>> torder;  // both in the order written, name and whether it is a type: for
                                                       // a call that names them, `spvMulExtended<S, uint>(a, b)`
};

struct StructDecl {
    SrcLoc loc;
    std::string name;
    ExprP align;  // `struct alignas(16) S`
    std::vector<StructMember> members;
    // `template <typename T, uint N> struct S { T elements[N]; ... };` (SPIRV-Cross's spvUnsafeArray): the parameters in
    // order, name and whether it is a type. S<float, 4> is made where it is named.
    std::vector<std::pair<std::string, bool>> tmpl;
    std::string index_member;  // the member its `operator[]` indexes ("" = no operator[])
    // Its other member functions, `operator[]` with another body among them (name "operator[]"): inlined where they are
    // called, with the object's members in scope.
    std::vector<FunctionDecl> methods;
};

// A struct template that wraps one texture (Civilization VI 1.4.6's texture-buffer emulation):
//   template<typename T, access a> struct TBuffer {
//     typedef texture2d<T,a> TY;  TY t2d;  TBuffer(TY t) : t2d(t) {}
//     METAL_FUNC vec<T,4> read(uint coord) const { ... t2d.read(...) ... }
//   };
// A variable `TBuffer<float, access::read> x(tex);` is the texture itself; `x.read(c)` inlines the method as a helper
// whose first parameter (named like the member) is that texture. Typedefs are expanded in the member, the
// constructor and the method signatures; an access parameter stands for any access (access is not part of a
// texture type here).
struct TextureWrapperDecl {
    SrcLoc loc;
    std::string name;
    std::vector<std::string> tparams;  // type parameters (deduced from the texture's sample type)
    TypeRef member_type;               // the texture type, in terms of tparams
    std::string member;
    std::vector<FunctionDecl> methods;  // params[0] is the member; tparams as above
};

// How deep statements and expressions may lie in each other, and how long one chain of operators may be: past it the source is
// refused, so that no source can overflow the stack (on_deep_stack in msl_to_air.cpp).
inline constexpr unsigned kMaxNesting = 2000;

struct Program {
    Arena arena;  // of all nodes
    Names names;
    std::vector<StructDecl> structs;
    std::vector<TextureWrapperDecl> wrappers;
    std::vector<StmtP> globals;  // Decl statements at file scope
    std::vector<FunctionDecl> functions;
};

// Parses the token stream; false with "line:col: message" in `err`.
bool parse_program(std::vector<Token> toks, Program& out, std::string& err);

// The built-in scalar / vector / texture / sampler type names the parser treats as types.
bool is_builtin_type_name(std::string_view n);

}  // namespace machlator::gfx::metal::msl
