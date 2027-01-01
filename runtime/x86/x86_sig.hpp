// The signature of a host function as the x86-64 translator wants it: one character for each argument and the result
// (third_party/aarchx/include/ocerz/abi.h), made from the function's C++ type while compiling.
//
//   v void   b B h H i u l L  integers of 1, 2, 4 and 8 bytes   f d D  float, double, long double
//   p pointer   c{...} a function handed over, with its own signature   {...} a structure by value, member by member
//   m (a result) an object the function makes at the address its caller gives
//
// '?' in a signature is a type nobody described: struct_text<> below is the place.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace machlator::x86 {

// The members of a structure that cannot be taken apart here (one with an array or a union in it, or no aggregate):
//   template <> struct struct_text<Matrix> { static constexpr const char* value = "{ffff}"; };
// or, in a structure of the runtime's own, a member  static constexpr const char* kNotation = "{ffff}";
template <typename T> struct struct_text { static constexpr const char* value = nullptr; };

namespace detail {

struct Text {
    char s[200]{};
    unsigned n = 0;
    constexpr void put(char c)
    {
        if (n < sizeof s - 1) s[n++] = c;
        else s[0] = '?';
    }
    constexpr void put(const char* t)
    {
        while (*t) put(*t++);
    }
};

struct Any {
    template <typename T> constexpr operator T() const noexcept;
};
template <std::size_t> using AnyAt = Any;
template <typename T, std::size_t... I>
constexpr auto takes(std::index_sequence<I...>) -> decltype(T{AnyAt<I>{}...}, true) { return true; }
template <typename T, std::size_t N, typename = void> struct Takes : std::false_type {};
template <typename T, std::size_t N>
struct Takes<T, N, std::void_t<decltype(takes<T>(std::make_index_sequence<N>{}))>> : std::true_type {};
template <typename T, std::size_t N = 16>
constexpr std::size_t members()
{
    if constexpr (N == 0) return 0;
    else if constexpr (Takes<T, N>::value) return N;
    else return members<T, N - 1>();
}

template <typename T> constexpr void one(Text& t, bool result, int depth);

template <typename... M> constexpr void all_members(Text& t) { (one<std::remove_cv_t<std::remove_reference_t<M>>>(t, false, 1), ...); }
template <typename... M> struct List {};
template <typename... M> constexpr void of_list(Text& t, List<M...>) { all_members<M...>(t); }

template <typename... M> auto apart_list(M&...) -> List<M...> { return {}; }
// the members' types, never run
template <typename T, std::size_t N>
auto taken_apart(T& v)
{
#define MLR_X86_APART(n, ...)                                  \
    else if constexpr (N == n)                                 \
    {                                                          \
        auto& [__VA_ARGS__] = v;                               \
        return apart_list(__VA_ARGS__);                        \
    }
    if constexpr (N == 0) return List<>{};
    MLR_X86_APART(1, a)
    MLR_X86_APART(2, a, b)
    MLR_X86_APART(3, a, b, c)
    MLR_X86_APART(4, a, b, c, d)
    MLR_X86_APART(5, a, b, c, d, e)
    MLR_X86_APART(6, a, b, c, d, e, f)
    MLR_X86_APART(7, a, b, c, d, e, f, g)
    MLR_X86_APART(8, a, b, c, d, e, f, g, h)
    MLR_X86_APART(9, a, b, c, d, e, f, g, h, i)
    MLR_X86_APART(10, a, b, c, d, e, f, g, h, i, j)
    MLR_X86_APART(11, a, b, c, d, e, f, g, h, i, j, k)
    MLR_X86_APART(12, a, b, c, d, e, f, g, h, i, j, k, l)
    MLR_X86_APART(13, a, b, c, d, e, f, g, h, i, j, k, l, m)
    MLR_X86_APART(14, a, b, c, d, e, f, g, h, i, j, k, l, m, n)
    MLR_X86_APART(15, a, b, c, d, e, f, g, h, i, j, k, l, m, n, o)
    MLR_X86_APART(16, a, b, c, d, e, f, g, h, i, j, k, l, m, n, o, p)
#undef MLR_X86_APART
}

// Whether a structure goes over in registers or as a copy (C++: by address when it has copying of its own).
template <typename T>
constexpr bool plain = std::is_trivially_copy_constructible_v<T> && std::is_trivially_destructible_v<T>;

template <typename R, typename... A> constexpr void whole(Text& t, int depth);

template <typename T> struct Callee { static constexpr bool known = false; };
template <typename R, typename... A> struct Callee<R (*)(A...)> {
    static constexpr bool known = true;
    static constexpr void put(Text& t) { whole<R, A...>(t, 1); }
};
template <typename R, typename... A> struct Callee<R (*)(A...) noexcept> : Callee<R (*)(A...)> {};

template <typename T>
constexpr void one(Text& t, bool result, int depth)
{
    using U = std::remove_cv_t<T>;
    if constexpr (std::is_void_v<U>) t.put('v');
    else if constexpr (std::is_reference_v<T> || std::is_null_pointer_v<U> || std::is_member_pointer_v<U>) t.put('p');
    else if constexpr (std::is_enum_v<U>) one<std::underlying_type_t<U>>(t, result, depth);
    else if constexpr (Callee<U>::known) {
        if (depth == 0 && !result) {
            t.put("c{");
            Callee<U>::put(t);
            t.put('}');
        } else {
            t.put('p');
        }
    } else if constexpr (std::is_pointer_v<U>) t.put('p');
    else if constexpr (std::is_same_v<U, bool>) t.put('B');
    else if constexpr (std::is_same_v<U, __int128> || std::is_same_v<U, unsigned __int128>) t.put("{LL}");
    else if constexpr (std::is_integral_v<U>)
        t.put(sizeof(U) == 1   ? (std::is_signed_v<U> || std::is_same_v<U, char> ? 'b' : 'B')
              : sizeof(U) == 2 ? (std::is_signed_v<U> ? 'h' : 'H')
              : sizeof(U) == 4 ? (std::is_signed_v<U> ? 'i' : 'u')
                               : (std::is_signed_v<U> ? 'l' : 'L'));
    else if constexpr (std::is_same_v<U, float>) t.put('f');
    else if constexpr (std::is_same_v<U, double>) t.put('d');
    else if constexpr (std::is_same_v<U, long double>) t.put('D');
    else if constexpr (std::is_same_v<U, _Complex float>) t.put("{ff}");
    else if constexpr (std::is_same_v<U, _Complex double>) t.put("{dd}");
    else if constexpr (std::is_class_v<U> || std::is_union_v<U>) {
        if constexpr (struct_text<U>::value != nullptr) t.put(struct_text<U>::value);
        else if constexpr (requires { U::kNotation; }) t.put(U::kNotation);
        else if constexpr (!plain<U>) t.put(result ? 'm' : 'p');
        else if constexpr (std::is_aggregate_v<U> && !std::is_union_v<U> && members<U>() != 0) {
            t.put('{');
            of_list(t, decltype(taken_apart<U, members<U>()>(std::declval<U&>())){});
            t.put('}');
        } else {
            t.put('?');
        }
    } else {
        t.put('?');
    }
}

template <typename R, typename... A>
constexpr void whole(Text& t, int depth)
{
    one<R>(t, true, depth);
    t.put('(');
    (one<A>(t, false, depth), ...);
    t.put(')');
}

template <typename R, typename... A>
constexpr Text text_of()
{
    Text t;
    whole<R, A...>(t, 0);
    return t;
}

constexpr bool described(const Text& t)
{
    for (unsigned i = 0; i < t.n; i++)
        if (t.s[i] == '?') return false;
    return true;
}

template <typename R, typename... A>
struct Kept {
    static constexpr Text text = text_of<R, A...>();
#ifdef MLR_X86_STRICT  // finds the types nobody described
    static_assert(described(text), "a function with a type without a description");
#endif
    static constexpr auto value = [] {
        std::array<char, text.n + 1> a{};
        for (unsigned i = 0; i < text.n; i++) a[i] = text.s[i];
        return a;
    }();
};

}  // namespace detail

// "i(pL)" for int(const char*, size_t)
template <typename R, typename... A> constexpr const char* notation() { return detail::Kept<R, A...>::value.data(); }

}  // namespace machlator::x86
