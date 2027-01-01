// Part of msl_parser.cpp: the templates and classes a source only computes with, resolved in its tokens before parsing.
//
// The parser has functions, function templates and struct templates with plain members. What it does not have, and what is
// gone after this:
//
//   - struct templates that have specialisations, or only types, constants and static functions:
//         template <typename T> struct Traits;
//         template <> struct Traits<float2> { typedef float Lane; enum { kLanes = 2 }; };
//         template <typename T> struct Grow<T, 2> { static vec<T, 4> of(vec<T, 2> v) { ... } };
//     `Traits<float2>::Lane` is written `float`, `Traits<float2>::kLanes` `2`, `Grow<float, 2>::of` is a function of that
//     name, made at its first use;
//   - alias templates: `template <typename T, uint N> using Vec = typename VecOf<T, N>::Type;`
//   - function templates that ask one of these about their own parameters: one function for every type it has an answer for;
//   - classes, and structs that are no templates, with a constructor. A local variable `Strip<Vertex> strip(vertices, count);`
//     becomes one variable for each member (`strip.member`), its member functions take these by reference in front of their
//     own parameters. An object can only be made so and only have its members and operator[] used: it cannot be copied or
//     handed on. A class without a constructor is a struct.
//
// Anything of these that cannot be resolved is a parse error at its line. A source without them is not touched (wanted()).
// Included in msl_parser.cpp, inside its unnamed namespace.

class TemplateLowering {
    using Toks = std::vector<Token>;
    using Bind = std::map<std::string_view, Toks>;  // what names stand for
    using NameSet = std::set<std::string_view>;

public:
    explicit TemplateLowering(Names& names) : names_(names) {}

    // Whether `template`, `class` or `struct` at `i` begins one of the above.
    static bool wanted(const Toks& in, size_t i) {
        if (word(in, i, "class")) {
            return i == 0 || !(punct(in, i - 1, "<") || punct(in, i - 1, ",") || word(in, i - 1, "enum"));
        }
        size_t k = i + 1;
        if (word(in, i, "struct")) return !(i > 0 && punct(in, i - 1, ">")) && punct(in, k + 1, "{") && constructed(in, k + 2, closing(in, k + 1), in[k].text);
        std::vector<Toks> params;
        if (!word(in, i, "template") || !punct(in, k, "<") || !pieces(in, k, params)) return false;
        if (word(in, k, "using")) return true;
        if (!word(in, k, "struct") || k + 3 >= in.size()) return false;
        if (punct(in, k + 2, "<")) return true;
        if (!punct(in, k + 2, "{")) return false;
        const std::string_view first = in[k + 3].text;
        if (first != "typedef" && first != "using" && first != "enum" && first != "static") return false;
        return !constructed(in, k + 3, closing(in, k + 2), in[k + 1].text);  // with a constructor: a texture wrapper
    }

    Toks run(const Toks& in) {
        std::vector<Decl> decls;
        for (size_t i = 0; i < in.size() && in[i].kind != Token::End;) {
            Decl d;
            d.from = i;
            d.at = i;
            if (word(in, i, "template") && punct(in, i + 1, "<")) {
                std::vector<Toks> ps;
                d.at = i + 1;
                if (!pieces(in, d.at, ps)) throw ParseError{in[i].loc, "unterminated template parameter list"};
                d.is_template = true;
                for (const Toks& p : ps) d.params.push_back(param(p));
            }
            d.to = end_of(in, d.at);
            i = d.to;
            decls.push_back(std::move(d));
        }
        for (Decl& d : decls) collect(in, d);
        for (auto it = groups_.begin(); it != groups_.end();) {
            const Group& g = it->second;
            const bool ours = !g.plain && std::any_of(g.specs.begin(), g.specs.end(), [](const Spec& s) { return s.special || !s.items.empty(); });
            it = ours ? std::next(it) : groups_.erase(it);
        }
        if (groups_.empty() && aliases_.empty() && classes_.empty() && renamed_.empty()) return in;

        Toks out;
        out.reserve(in.size() + in.size() / 4);
        for (const Decl& d : decls) {
            if (d.gone || (!d.group.empty() && groups_.count(d.group))) continue;
            Toks text(in.begin() + static_cast<std::ptrdiff_t>(d.from), in.begin() + static_cast<std::ptrdiff_t>(d.to));
            if (const auto s = renamed_.find(d.from); s != renamed_.end()) text = s->second;
            if (mentions(text)) {
                text = d.is_template ? function_template(in, d) : resolved(text, {});
                if (!classes_.empty()) text = objects(text);
            }
            append(out, made_);  // the functions it needs
            made_.clear();
            append(out, text);
        }
        if (!in.empty()) out.push_back(in.back());
        return out;
    }

private:
    struct Param {
        std::string_view name;
        bool type = true;  // or an integer
        Toks text, def;    // as written; its default
    };
    struct Item {
        enum Kind { Type, Value, Function } kind = Type;
        std::string_view name;
        Toks type;    // Function: what it returns; Value: its type, if one is written
        Toks params;  // Function: between the parentheses
        Toks text;    // the type, the value, the function's body with its braces
    };
    struct Spec {  // the template itself, or a specialisation (special) for `pattern`
        std::vector<Param> params;
        std::vector<Toks> pattern;
        std::vector<Item> items;
        bool special = false, defined = false;
    };
    struct Group {
        std::vector<Spec> specs;
        bool plain = false;  // has members of its own: a struct like others
    };
    struct Alias {
        std::vector<Param> params;
        Toks type;
    };
    struct Member {
        Toks type, bounds;
        std::string_view name;
        bool pointer() const { return !type.empty() && std::any_of(type.begin(), type.end(), [](const Token& t) { return t.text == "*"; }); }
    };
    struct Class {
        std::vector<Param> params;
        std::vector<Member> members;
        bool has_ctor = false;
        std::vector<Member> ctor_params;
        std::map<std::string_view, Toks> inits;
        Toks ctor_body;
        std::vector<Item> methods;
    };
    struct Decl {  // [from, to) at file scope; at: past `template <...>`
        size_t from = 0, at = 0, to = 0;
        bool is_template = false, gone = false;
        std::vector<Param> params;
        std::string_view group;  // of the struct template it declares or specialises
    };
    struct Instance {  // a static function or a member function, by its full name
        const std::vector<Item>* items = nullptr;
        std::string_view name;
        Bind bind;
        const Class* object = nullptr;  // a member function's
        std::string prefix;             // "X<float>::"
        bool made = false;
    };

    static constexpr std::string_view kIndex = "operator[]";
    Names& names_;
    std::map<std::string_view, Group> groups_;
    std::map<std::string_view, Alias> aliases_;
    std::map<std::string_view, Class> classes_;
    std::map<size_t, Toks> renamed_;  // Decl::from -> the declaration to read in its place
    std::map<std::string, Instance, std::less<>> instances_;
    Toks made_;  // functions made for the declaration being read
    SrcLoc why_at_;
    std::string why_;
    size_t work_ = 0;

    // ---- tokens ----
    static bool word(const Toks& t, size_t i, std::string_view s) { return i < t.size() && t[i].kind == Token::Ident && t[i].text == s; }
    static bool punct(const Toks& t, size_t i, std::string_view s) { return i < t.size() && t[i].kind == Token::Punct && t[i].text == s; }
    static void append(Toks& out, const Toks& t) { out.insert(out.end(), t.begin(), t.end()); }
    static Toks cut(const Toks& t, size_t from, size_t to) {
        return from < to ? Toks(t.begin() + static_cast<std::ptrdiff_t>(from), t.begin() + static_cast<std::ptrdiff_t>(to)) : Toks();
    }
    static Token mark(std::string_view s, SrcLoc l) {
        Token t;
        t.kind = Token::Punct;
        t.text = s;
        t.loc = l;
        return t;
    }
    Token named(std::string_view s, SrcLoc l) {
        Token t;
        t.kind = Token::Ident;
        t.text = names_(s).str();
        t.loc = l;
        return t;
    }
    static bool same(const Token& a, const Token& b) {
        return a.kind == b.kind && (a.kind == Token::IntLit ? a.int_value == b.int_value : a.text == b.text);
    }
    static bool same(const Toks& a, const Toks& b) {
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](const Token& x, const Token& y) { return same(x, y); });
    }

    // The bracket that closes the one at `i`.
    static size_t closing(const Toks& t, size_t i) {
        int depth = 0;
        for (size_t k = i; k < t.size(); ++k) {
            if (t[k].kind != Token::Punct || t[k].text.size() != 1) continue;
            const char c = t[k].text[0];
            if (c == '(' || c == '[' || c == '{') ++depth;
            if ((c == ')' || c == ']' || c == '}') && --depth == 0) return k;
        }
        throw ParseError{t[i].loc, "unterminated '" + std::string(t[i].text) + "'"};
    }

    // Whether [from, to), the body of the struct or class `name`, has a constructor of it.
    static bool constructed(const Toks& t, size_t from, size_t to, std::string_view name) {
        for (size_t i = from; i < to; ++i) {
            if (word(t, i, name) && punct(t, i + 1, "(")) return true;
            if (punct(t, i, "(") || punct(t, i, "[") || punct(t, i, "{")) i = closing(t, i);
        }
        return false;
    }

    // What lies between `<` at `at` and its `>`, at its commas; `at` is then past the `>`. False when it has none.
    static bool pieces(const Toks& in, size_t& at, std::vector<Toks>& out) {
        out.clear();
        int angles = 1, others = 0;
        Toks piece;
        for (size_t i = at + 1; i < in.size() && in[i].kind != Token::End; ++i) {
            const Token& t = in[i];
            int closed = 0;
            if (t.kind == Token::Punct) {
                const std::string_view s = t.text;
                if (s == ";") return false;
                if (s == "(" || s == "[" || s == "{") ++others;
                if ((s == ")" || s == "]" || s == "}") && --others < 0) return false;
                if (others == 0) {
                    if (s == "<") ++angles;
                    if (s == ">" || s == ">>") closed = static_cast<int>(s.size());
                    if (s == "," && angles == 1) {
                        out.push_back(std::move(piece));
                        piece.clear();
                        continue;
                    }
                }
            }
            if (closed == 0) {
                piece.push_back(t);
                continue;
            }
            for (; closed > 0; --closed) {
                if (--angles == 0) {
                    if (closed > 1) return false;
                    if (!piece.empty() || !out.empty()) out.push_back(std::move(piece));
                    at = i + 1;
                    return true;
                }
                piece.push_back(mark(">", t.loc));
            }
        }
        return false;
    }

    // `t` at its commas outside of any brackets.
    static std::vector<Toks> listed(const Toks& t) {
        std::vector<Toks> out;
        if (t.empty()) return out;
        out.emplace_back();
        for (size_t i = 0; i < t.size(); ++i) {
            if (punct(t, i, ",")) {
                out.emplace_back();
                continue;
            }
            size_t end = i;
            std::vector<Toks> args;
            if (punct(t, i, "(") || punct(t, i, "[") || punct(t, i, "{")) {
                end = closing(t, i);
            } else if (i > 0 && t[i - 1].kind == Token::Ident && punct(t, i, "<") && pieces(t, end, args)) {
                --end;  // `X<a, b>`: these commas are its own. `a < b, c > d` is read so too, as in C++ after a template's name
            }
            for (; i < end; ++i) out.back().push_back(t[i]);
            out.back().push_back(t[i]);
        }
        return out;
    }

    // Past the declaration that begins at `i`: its `;`, or the body of a function.
    static size_t end_of(const Toks& in, size_t i) {
        const size_t from = i;
        bool value = false;
        for (; i < in.size() && in[i].kind != Token::End; ++i) {
            if (in[i].kind != Token::Punct) continue;
            const std::string_view s = in[i].text;
            if (s == ";" || s == "}") return i + 1;  // `}`: of a namespace
            if (s == "=") value = true;
            if (s == "(" || s == "[") i = closing(in, i);
            if (s == "{") {
                if (word(in, from, "namespace")) return i + 1;
                const bool body = !value && i > from && (punct(in, i - 1, ")") || punct(in, i - 1, "]"));
                i = closing(in, i);
                if (body) return i + 1;
            }
        }
        return i;
    }

    // ---- what the source declares ----
    static Param param(const Toks& t) {
        Param p;
        p.text = t;
        size_t end = 0;
        while (end < t.size() && !punct(t, end, "=")) ++end;
        if (end < t.size()) p.def = cut(t, end + 1, t.size());
        p.type = word(t, 0, "typename") || word(t, 0, "class");
        if (end >= 2 && t[end - 1].kind == Token::Ident) p.name = t[end - 1].text;  // `typename = X`: none
        return p;
    }

    void collect(const Toks& in, Decl& d) {
        const size_t i = d.at;
        if (d.is_template && word(in, i, "using") && i + 2 < d.to && punct(in, i + 2, "=")) {
            aliases_[in[i + 1].text] = {d.params, cut(in, i + 3, d.to - 1)};
            d.gone = true;
            return;
        }
        const bool of_class = word(in, i, "class") || (!d.is_template && wanted(in, i));
        if ((!of_class && !(d.is_template && word(in, i, "struct"))) || i + 2 >= d.to || in[i + 1].kind != Token::Ident) return;
        const std::string_view name = in[i + 1].text;
        size_t body = i + 2;
        std::vector<Toks> pattern;
        const bool special = punct(in, body, "<");
        if (special && !pieces(in, body, pattern)) return;
        const bool defined = punct(in, body, "{");
        if (!defined && !punct(in, body, ";")) return;  // `struct S : B { ... }`, `struct S f()`
        const Toks inner = defined ? cut(in, body + 1, closing(in, body)) : Toks();
        if (of_class) {
            if (special) throw ParseError{in[i].loc, "specialisations of class '" + std::string(name) + "' are not supported"};
            if (!defined) {
                d.gone = true;
                return;
            }
            Class c;
            c.params = d.params;
            if (!members(name, inner, c)) {
                Toks s = cut(in, d.from, body + 1);
                s[i - d.from].text = "struct";
                append(s, without_labels(inner));
                append(s, cut(in, closing(in, body), d.to));
                renamed_[d.from] = std::move(s);
                return;
            }
            if (!classes_.emplace(name, std::move(c)).second) throw ParseError{in[i].loc, "redefinition of class " + std::string(name)};
            d.gone = true;
            return;
        }
        Spec s;
        s.params = d.params;
        s.pattern = std::move(pattern);
        for (Toks& p : s.pattern) canonical(p);
        s.special = special;
        s.defined = defined;
        Group& g = groups_[name];
        if (!items(inner, s)) g.plain = true;
        g.specs.push_back(std::move(s));
        d.group = name;
    }

    static bool label(const Toks& b, size_t i) {
        return (word(b, i, "public") || word(b, i, "private") || word(b, i, "protected")) && punct(b, i + 1, ":");
    }
    static Toks without_labels(const Toks& b) {
        Toks out;
        for (size_t i = 0; i < b.size(); ++i) {
            if (label(b, i)) ++i;
            else out.push_back(b[i]);
        }
        return out;
    }
    static size_t semicolon(const Toks& b, size_t i) {
        for (size_t k = i; k < b.size(); ++k) {
            if (punct(b, k, "(") || punct(b, k, "[") || punct(b, k, "{")) k = closing(b, k);
            else if (punct(b, k, ";")) return k;
        }
        throw ParseError{b[i].loc, "a declaration without its ';'"};
    }
    // Past the type and the name of the declaration at `i`: its `(`, `[`, `=`, `{`, `,` or `;`.
    static size_t past_name(const Toks& b, size_t i) {
        std::vector<Toks> args;
        while (i < b.size()) {
            if (punct(b, i, "<") && pieces(b, i, args)) continue;
            if (punct(b, i, "(") || punct(b, i, "[") || punct(b, i, "=") || punct(b, i, "{") || punct(b, i, ",") || punct(b, i, ";")) break;
            ++i;
        }
        return i;
    }
    static Toks without_storage(const Toks& t) {  // `static inline T` -> T
        Toks out;
        for (const Token& x : t) {
            if (x.text != "static" && x.text != "inline" && x.text != "constexpr" && x.text != "METAL_FUNC" && x.text != "explicit") out.push_back(x);
        }
        return out;
    }
    // The function whose `(` is at `open`, declared from `i` on; `i` is then past its body.
    static Item function(const Toks& b, size_t& i, size_t open) {
        Item f;
        f.kind = Item::Function;
        const bool index = open >= i + 3 && word(b, open - 3, "operator") && punct(b, open - 2, "[");
        if (open == i || (!index && b[open - 1].kind != Token::Ident)) throw ParseError{b[i].loc, "a member function without a name"};
        f.name = index ? kIndex : b[open - 1].text;
        f.type = without_storage(cut(b, i, open - (index ? 3 : 1)));
        const size_t end = closing(b, open);
        f.params = cut(b, open + 1, end);
        size_t body = end + 1;
        while (body < b.size() && b[body].kind == Token::Ident) ++body;  // const, thread
        if (!punct(b, body, "{")) throw ParseError{b[open].loc, "expected the body of " + std::string(f.name)};
        const size_t last = closing(b, body);
        f.text = cut(b, body, last + 1);
        i = last + 1;
        return f;
    }

    // The types, constants and static functions of a struct template. False: it has other members too.
    static bool items(const Toks& b, Spec& s) {
        for (size_t i = 0; i < b.size();) {
            if (punct(b, i, ";")) {
                ++i;
            } else if (label(b, i)) {
                i += 2;
            } else if (word(b, i, "typedef") || word(b, i, "using")) {
                const size_t end = semicolon(b, i);
                Item t;
                const bool alias = b[i].text == "using";
                if (end < i + 3 || (alias && !punct(b, i + 2, "="))) return false;
                t.name = alias ? b[i + 1].text : b[end - 1].text;
                t.text = alias ? cut(b, i + 3, end) : cut(b, i + 1, end - 1);
                s.items.push_back(std::move(t));
                i = end + 1;
            } else if (word(b, i, "enum")) {
                size_t open = i;
                while (open < b.size() && !punct(b, open, "{") && !punct(b, open, ";")) ++open;
                if (!punct(b, open, "{")) return false;
                const size_t end = closing(b, open);
                Toks last;
                for (const Toks& e : listed(cut(b, open + 1, end))) {
                    if (e.empty()) continue;  // after the last comma
                    Item v;
                    v.kind = Item::Value;
                    v.name = e[0].text;
                    Token one = mark("", e[0].loc);
                    one.kind = Token::IntLit;
                    one.text = "1";
                    one.int_value = 1;
                    if (e.size() > 2 && punct(e, 1, "=")) {
                        v.text = cut(e, 2, e.size());
                    } else if (last.empty()) {
                        one.text = "0";
                        one.int_value = 0;
                        v.text = {one};
                    } else {
                        v.text = {mark("(", e[0].loc)};
                        append(v.text, last);
                        for (const Token& t : {mark(")", e[0].loc), mark("+", e[0].loc), one}) v.text.push_back(t);
                    }
                    last = v.text;
                    s.items.push_back(std::move(v));
                }
                i = end + 1;
            } else if (word(b, i, "static") || word(b, i, "constexpr")) {
                const size_t k = past_name(b, i);
                if (punct(b, k, "(")) {
                    s.items.push_back(function(b, i, k));
                    continue;
                }
                if (!punct(b, k, "=") || k == i || b[k - 1].kind != Token::Ident) return false;
                const size_t end = semicolon(b, k);
                Item v;
                v.kind = Item::Value;
                v.name = b[k - 1].text;
                for (const Token& t : cut(b, i, k - 1)) {
                    if (!is_qualifier(t.text)) v.type.push_back(t);
                }
                v.text = cut(b, k + 1, end);
                s.items.push_back(std::move(v));
                i = end + 1;
            } else {
                return false;
            }
        }
        return true;
    }

    // The members of a class. False: it has no constructor.
    static bool members(std::string_view name, const Toks& b, Class& c) {
        if (!constructed(b, 0, b.size(), name)) return false;
        for (size_t i = 0; i < b.size();) {
            if (punct(b, i, ";")) {
                ++i;
                continue;
            }
            if (label(b, i)) {
                i += 2;
                continue;
            }
            for (const char* w : {"typedef", "using", "enum", "template", "friend", "virtual"}) {
                if (word(b, i, w)) throw ParseError{b[i].loc, "'" + std::string(w) + "' in class " + std::string(name) + " is not supported"};
            }
            const size_t k = past_name(b, i);
            if (k == b.size() || k == i) throw ParseError{b[i].loc, "unexpected '" + std::string(b[i].text) + "' in class " + std::string(name)};
            const Token& last = b[k - 1];
            if (last.text == "operator" && punct(b, k, "[") && punct(b, k + 1, "]") && punct(b, k + 2, "(")) {
                c.methods.push_back(function(b, i, k + 2));
                continue;
            }
            if (last.kind != Token::Ident || last.text == "operator" || punct(b, k, "{")) throw ParseError{b[i].loc, "this member of class " + std::string(name) + " is not supported"};
            if (punct(b, k, "(") && last.text == name) {
                if (c.has_ctor) throw ParseError{last.loc, "class " + std::string(name) + " has two constructors"};
                c.has_ctor = true;
                const size_t end = closing(b, k);
                for (const Toks& p : listed(cut(b, k + 1, end))) c.ctor_params.push_back(variable(p));
                i = end + 1;
                while (punct(b, i, ":") || punct(b, i, ",")) {
                    if (i + 2 >= b.size() || !(punct(b, i + 2, "(") || punct(b, i + 2, "{"))) throw ParseError{b[i].loc, "expected a member and its value"};
                    const size_t close = closing(b, i + 2);
                    c.inits[b[i + 1].text] = cut(b, i + 3, close);
                    i = close + 1;
                }
                if (!punct(b, i, "{")) throw ParseError{last.loc, "expected the body of the constructor of " + std::string(name)};
                const size_t close = closing(b, i);
                c.ctor_body = cut(b, i + 1, close);
                i = close + 1;
            } else if (punct(b, k, "(")) {
                c.methods.push_back(function(b, i, k));
            } else {
                const size_t end = semicolon(b, i);
                const std::vector<Toks> names = listed(cut(b, i, end));
                Member first = variable(names[0]);
                c.members.push_back(first);
                for (size_t n = 1; n < names.size(); ++n) {
                    Toks more = first.type;
                    append(more, names[n]);
                    c.members.push_back(variable(more));
                }
                i = end + 1;
            }
        }
        // Member functions get a pointer by its value (member_params): none may point it elsewhere.
        for (const Member& m : c.members) {
            if (!m.pointer()) continue;
            for (const Item& f : c.methods) {
                for (size_t i = 0; i < f.text.size(); ++i) {
                    if (!word(f.text, i, m.name) || (i > 0 && punct(f.text, i - 1, "."))) continue;
                    const std::string_view after = i + 1 < f.text.size() ? f.text[i + 1].text : "", before = i > 0 ? f.text[i - 1].text : "";
                    if (after == "=" || after == "+=" || after == "-=" || after == "++" || after == "--" || before == "++" || before == "--") {
                        throw ParseError{f.text[i].loc, "a member function that changes the pointer '" + std::string(m.name) + "' is not supported"};
                    }
                }
            }
        }
        return true;
    }
    static Member variable(const Toks& t) {
        Member m;
        const size_t k = past_name(t, 0);
        if (k < 2 || t[k - 1].kind != Token::Ident || (k < t.size() && !punct(t, k, "["))) {
            throw ParseError{t.empty() ? SrcLoc{} : t[0].loc, "expected a type and a name"};
        }
        m.name = t[k - 1].text;
        m.type = cut(t, 0, k - 1);
        m.bounds = cut(t, k, t.size());
        return m;
    }

    bool mentions(const Toks& t) const {
        return std::any_of(t.begin(), t.end(), [&](const Token& x) {
            return x.kind == Token::Ident && (groups_.count(x.text) || aliases_.count(x.text) || classes_.count(x.text));
        });
    }

    // ---- what they answer ----
    bool cannot(SrcLoc l, std::string why) {
        why_at_ = l;
        why_ = std::move(why);
        return false;
    }
    static std::string text_of(const Toks& t) {
        std::string s;
        for (const Token& x : t) s += x.text;
        return s;
    }

    // The value of the integer expression at `at`, which is then past it: numbers, + - * / % << >> & | ^ ~, parentheses and
    // `uint(...)`. False when it is not one.
    static bool computed(const Toks& t, size_t& at, int least, int64_t& v) {
        static constexpr std::pair<std::string_view, int> kLevels[] = {{"|", 1}, {"^", 2}, {"&", 3}, {"<<", 4}, {">>", 4},
                                                                       {"+", 5}, {"-", 5}, {"*", 6}, {"/", 6}, {"%", 6}};
        const bool cast = (word(t, at, "uint") || word(t, at, "int") || word(t, at, "size_t")) && punct(t, at + 1, "(");
        if (cast) ++at;
        if (at >= t.size()) return false;
        if (punct(t, at, "(")) {
            if (!computed(t, ++at, 1, v) || !punct(t, at, ")")) return false;
            ++at;
        } else if (punct(t, at, "-") || punct(t, at, "~")) {
            const bool minus = t[at].text == "-";
            if (!computed(t, ++at, 7, v)) return false;
            v = minus ? static_cast<int64_t>(0 - static_cast<uint64_t>(v)) : ~v;
        } else if (t[at].kind == Token::IntLit) {
            v = static_cast<int64_t>(t[at++].int_value);
        } else {
            return false;
        }
        while (at < t.size() && t[at].kind == Token::Punct) {
            const auto op = std::find_if(std::begin(kLevels), std::end(kLevels), [&](const auto& l) { return l.first == t[at].text; });
            if (op == std::end(kLevels) || op->second < least) return true;
            int64_t r = 0;
            if (!computed(t, ++at, op->second + 1, r)) return false;
            const uint64_t a = static_cast<uint64_t>(v), b = static_cast<uint64_t>(r);
            const std::string_view s = op->first;
            if ((s == "/" || s == "%") && (r <= 0 || v < 0)) return false;
            if ((s == "<<" || s == ">>") && (b > 31 || v < 0)) return false;
            v = static_cast<int64_t>(s == "+" ? a + b : s == "-" ? a - b : s == "*" ? a * b : s == "/" ? a / b : s == "%" ? a % b
                                     : s == "<<" ? a << b : s == ">>" ? a >> b : s == "&" ? (a & b) : s == "|" ? (a | b) : (a ^ b));
        }
        return true;
    }

    // One spelling for one type or number: `metal::vec<float, 3>` is float3, `uint(1 + 1)` is 2.
    void canonical(Toks& t) {
        for (size_t i = 0; i + 1 < t.size();) {
            if (word(t, i, "metal") && punct(t, i + 1, "::")) t.erase(t.begin() + static_cast<std::ptrdiff_t>(i), t.begin() + static_cast<std::ptrdiff_t>(i) + 2);
            else ++i;
        }
        size_t end = 0;
        int64_t v = 0;
        if (t.size() > 1 && computed(t, end, 1, v) && end == t.size() && v >= 0) {
            Token n = named(std::to_string(v), t[0].loc);
            n.kind = Token::IntLit;
            n.int_value = static_cast<uint64_t>(v);
            t = {n};
        }
        if (t.size() == 6 && word(t, 0, "vec") && punct(t, 1, "<") && t[2].kind == Token::Ident && t[4].kind == Token::IntLit &&
            t[4].int_value >= 2 && t[4].int_value <= 4 && is_builtin_type_name(std::string(t[2].text) + "2")) {
            t = {named(std::string(t[2].text) + std::to_string(t[4].int_value), t[0].loc)};
        }
    }

    // The arguments at `<`, `at` then past them. `open`: parameters of a function template nothing is known of yet.
    bool arguments(const Toks& in, size_t& at, const Bind& b, const NameSet& open, std::vector<Toks>& out) {
        const SrcLoc l = in[at].loc;
        std::vector<Toks> raw;
        if (!pieces(in, at, raw)) return cannot(l, "unterminated template argument list");
        for (const Toks& r : raw) {
            Toks a;
            if (!resolve(r, b, open, a)) return false;
            for (const Token& t : a) {
                if (t.kind == Token::Ident && open.count(t.text)) return cannot(l, "'" + std::string(t.text) + "' is not known here");
            }
            canonical(a);
            out.push_back(std::move(a));
        }
        return true;
    }
    bool bind_all(const std::vector<Param>& ps, std::vector<Toks>& args, Bind& own, SrcLoc l) {
        if (args.size() > ps.size()) return cannot(l, "too many template arguments");
        for (size_t i = 0; i < ps.size(); ++i) {
            if (i == args.size()) {
                Toks d;
                if (ps[i].def.empty()) return cannot(l, "too few template arguments");
                if (!resolve(ps[i].def, own, {}, d)) return false;
                canonical(d);
                args.push_back(std::move(d));
            }
            if (!ps[i].name.empty()) own[ps[i].name] = args[i];
        }
        return true;
    }

    // Whether the argument `a` is one for `p` of a specialisation, whose parameters are then in `own`.
    bool fits(const Toks& p, const Toks& a, const Spec& s, Bind& own) {
        const auto param_at = [&](size_t i) {
            return std::find_if(s.params.begin(), s.params.end(), [&](const Param& x) { return p[i].kind == Token::Ident && p[i].text == x.name; });
        };
        const auto bind = [&](const Param& x, Toks v) {
            const bool number = v.size() == 1 && v[0].kind == Token::IntLit;
            if (v.empty() || (x.type ? number : is_builtin_type_name(v[0].text))) return false;
            const auto [it, fresh] = own.emplace(x.name, v);
            return fresh || same(it->second, v);
        };
        // `vec<T, N>` for float3.
        if (p.size() == 6 && word(p, 0, "vec") && a.size() == 1 && a[0].kind == Token::Ident && is_builtin_type_name(a[0].text)) {
            const std::string_view n = a[0].text;
            if (n.size() < 4 || n.back() < '2' || n.back() > '4' || n.find('x') != std::string_view::npos || n.substr(0, 7) == "packed_") return false;
            Token lane = a[0], count = a[0];
            lane.text = n.substr(0, n.size() - 1);
            count.kind = Token::IntLit;
            count.text = n.substr(n.size() - 1);
            count.int_value = static_cast<uint64_t>(n.back() - '0');
            for (const auto& [at, v] : {std::pair<size_t, Token>{2, lane}, std::pair<size_t, Token>{4, count}}) {
                const auto x = param_at(at);
                if (x == s.params.end() ? !same(p[at], v) : !bind(*x, {v})) return false;
            }
            return true;
        }
        size_t last = p.size();  // the last parameter in `p`: it takes all but what follows it
        while (last > 0 && param_at(last - 1) == s.params.end()) --last;
        size_t k = 0;
        for (size_t i = 0; i < p.size(); ++i) {
            const auto x = param_at(i);
            if (x == s.params.end()) {
                if (k == a.size() || !same(p[i], a[k++])) return false;
                continue;
            }
            size_t end = k;
            if (i + 1 == last) {
                if (a.size() < k + p.size() - last) return false;
                end = a.size() - (p.size() - last);
            } else {
                while (end < a.size() && !same(a[end], p[i + 1])) ++end;
            }
            if (!bind(*x, cut(a, k, end))) return false;
            k = end;
        }
        return k == a.size();
    }
    // Whether everything `a` is for, `b` is for too.
    bool within(const Spec& a, const Spec& b) {
        Bind any;
        for (size_t i = 0; i < a.pattern.size(); ++i) {
            if (!fits(b.pattern[i], a.pattern[i], b, any)) return false;
        }
        return true;
    }

    // The specialisation for these arguments, else the template itself; null when that has no body.
    const Spec* choose(std::string_view name, const Group& g, std::vector<Toks>& args, Bind& own, SrcLoc l) {
        const auto itself = std::find_if(g.specs.begin(), g.specs.end(), [](const Spec& s) { return !s.special; });
        Bind defaults;
        if (itself != g.specs.end() && !bind_all(itself->params, args, defaults, l)) return nullptr;
        const Spec* best = nullptr;
        for (const Spec& s : g.specs) {
            if (!s.special || s.pattern.size() != args.size()) continue;
            Bind mine;
            bool fit = true;
            for (size_t i = 0; i < args.size() && fit; ++i) fit = fits(s.pattern[i], args[i], s, mine);
            if (!fit || (best && !within(s, *best))) continue;  // the narrowest
            best = &s;
            own = std::move(mine);
        }
        if (best) return best;
        if (itself != g.specs.end() && itself->defined) {
            own = std::move(defaults);
            return &*itself;
        }
        cannot(l, "'" + full_name(name, args) + "' is not defined");
        return nullptr;
    }
    static std::string full_name(std::string_view name, const std::vector<Toks>& args) {
        std::string s(name);
        if (args.empty()) return s;
        for (size_t i = 0; i < args.size(); ++i) s += (i ? ", " : "<") + text_of(args[i]);
        return s + ">";
    }

    // `X<args>::name`.
    bool answer(std::string_view group, std::vector<Toks>& args, const Token& name, Toks& out) {
        Bind own;
        const Spec* s = choose(group, groups_.at(group), args, own, name.loc);
        if (!s) return false;
        const std::string prefix = full_name(group, args) + "::";
        for (const Item& it : s->items) {  // each may name those before it
            if (it.kind == Item::Function) {
                const Token full = named(prefix + std::string(it.name), name.loc);
                own[it.name] = {full};
                continue;
            }
            Toks v;
            if (!resolve(it.text, own, {}, v)) continue;
            if (it.kind == Item::Value && (v.size() > 1 || !it.type.empty())) {
                Toks t;
                if (!resolve(it.type, own, {}, t)) continue;
                t.push_back(mark("(", name.loc));
                append(t, v);
                t.push_back(mark(")", name.loc));
                v = std::move(t);
            }
            own[it.name] = std::move(v);
        }
        const auto item = std::find_if(s->items.begin(), s->items.end(), [&](const Item& x) { return x.name == name.text; });
        if (item == s->items.end() || !own.count(name.text)) return cannot(name.loc, "'" + prefix + std::string(name.text) + "' is not defined");
        if (item->kind == Item::Function) {
            for (const Item& it : s->items) {
                if (it.kind != Item::Function) continue;
                Instance& f = instances_[prefix + std::string(it.name)];
                if (f.items) continue;
                f.items = &s->items;
                f.name = it.name;
                f.bind = own;
            }
            make(prefix + std::string(name.text));
        }
        for (Token t : own[name.text]) {
            t.loc = name.loc;
            out.push_back(t);
        }
        return true;
    }

    // The functions of an instance into made_, once, and the instances they call.
    void make(std::string_view full) {
        const auto it = instances_.find(full);
        if (it == instances_.end() || it->second.made) return;
        Instance& f = it->second;
        f.made = true;
        for (const Item& x : *f.items) {
            if (x.kind != Item::Function || x.name != f.name) continue;
            const SrcLoc l = x.text[0].loc;
            if (f.object) {
                for (const Toks& p : listed(x.params)) {
                    if (p.size() < 2) continue;  // none, void
                    const std::string_view n = variable(p).name;
                    if (std::any_of(f.object->members.begin(), f.object->members.end(), [&](const Member& m) { return m.name == n; })) {
                        throw ParseError{p[0].loc, "a parameter with the name of the member '" + std::string(n) + "' is not supported"};
                    }
                }
            }
            Toks decl = resolved(x.type, f.bind);
            decl.push_back(named(full, l));
            decl.push_back(mark("(", l));
            if (f.object) append(decl, member_params(*f.object, f.bind, l));
            const Toks params = resolved(x.params, f.bind);
            const bool none = params.empty() || (params.size() == 1 && params[0].text == "void");
            if (f.object && !f.object->members.empty() && !none) decl.push_back(mark(",", l));
            if (!none) append(decl, params);
            decl.push_back(mark(")", l));
            const Toks body = resolved(f.object ? member_body(f, x.text) : x.text, f.bind);
            append(decl, body);
            for (const Token& t : body) {
                if (t.kind == Token::Ident && t.text.find("::") != std::string_view::npos) make(t.text);
            }
            append(made_, decl);
        }
    }

    // `in` with the names of `b` and the templates' answers put in. False, with why_, when one of these has none.
    bool resolve(const Toks& in, const Bind& b, const NameSet& open, Toks& out) {
        for (size_t i = 0; i < in.size(); ++i) {
            const Token& t = in[i];
            if (++work_ > 4u << 20) throw ParseError{t.loc, "templates nested too deeply"};
            const bool of_other = !out.empty() && out.back().kind == Token::Punct &&  // x.name, a::name
                                  (out.back().text == "." || out.back().text == "->" || out.back().text == "::");
            if (t.kind != Token::Ident || of_other) {
                out.push_back(t);
                continue;
            }
            if (t.text == "typename") continue;
            if (const auto known = b.find(t.text); known != b.end()) {
                for (Token x : known->second) {
                    x.loc = t.loc;
                    out.push_back(x);
                }
                continue;
            }
            const auto alias = aliases_.find(t.text);
            const bool group = alias == aliases_.end() && groups_.count(t.text) != 0;
            if ((alias == aliases_.end() && !group) || !punct(in, i + 1, "<")) {
                out.push_back(t);
                continue;
            }
            size_t at = i + 1;
            std::vector<Toks> args;
            if (depth_ > 200) throw ParseError{t.loc, "templates nested too deeply"};
            ++depth_;
            bool ok = arguments(in, at, b, open, args);
            if (ok && !group) {
                Bind own;
                ok = bind_all(alias->second.params, args, own, t.loc) && resolve(alias->second.type, own, {}, out);
            } else if (ok) {
                if (!punct(in, at, "::") || at + 1 >= in.size() || in[at + 1].kind != Token::Ident) {
                    throw ParseError{t.loc, "an object of '" + std::string(t.text) + "', a template with specialisations, is not supported"};
                }
                ok = answer(t.text, args, in[at + 1], out);
                at += 2;
            }
            --depth_;
            if (!ok) return false;
            i = at - 1;
        }
        return true;
    }
    int depth_ = 0;
    Toks resolved(const Toks& in, const Bind& b) {
        Toks out;
        if (!resolve(in, b, {}, out)) throw ParseError{why_at_, why_};
        return out;
    }

    // A function template that names the above: as it is when they do not depend on its parameters, else one function for
    // every type and number they are specialised for.
    Toks function_template(const Toks& in, const Decl& d) {
        const Toks decl = cut(in, d.at, d.to);
        const SrcLoc l = in[d.from].loc;
        NameSet open;
        for (const Param& p : d.params) open.insert(p.name);
        const auto header = [&](const NameSet& left) {
            Toks h{named("template", l), mark("<", l)};
            for (const Param& p : d.params) {
                if (!p.name.empty() && !left.count(p.name)) continue;
                if (h.size() > 2) h.push_back(mark(",", l));
                append(h, p.text);
            }
            h.push_back(mark(">", l));
            return h.size() > 3 || d.params.empty() ? h : Toks();
        };
        Toks once;
        if (resolve(decl, {}, open, once)) {
            Toks out = header(open);
            append(out, once);
            return out;
        }
        if (word(decl, 0, "struct")) throw ParseError{why_at_, why_};
        std::vector<const Param*> asked;  // parameters among the arguments of these templates
        for (size_t i = 0; i < decl.size(); ++i) {
            size_t end = i + 1;
            std::vector<Toks> args;
            if (decl[i].kind != Token::Ident || !(groups_.count(decl[i].text) || aliases_.count(decl[i].text)) || !punct(decl, end, "<") || !pieces(decl, end, args)) continue;
            for (size_t k = i + 2; k < end; ++k) {
                for (const Param& p : d.params) {
                    if (decl[k].kind == Token::Ident && decl[k].text == p.name && std::find(asked.begin(), asked.end(), &p) == asked.end()) asked.push_back(&p);
                }
            }
        }
        std::vector<std::vector<Token>> choices(asked.size());
        size_t combinations = asked.empty() ? 0 : 1;
        for (size_t k = 0; k < asked.size(); ++k) {
            for (const auto& [name, g] : groups_) {
                for (const Spec& s : g.specs) {
                    for (const Toks& p : s.pattern) {
                        if (p.size() != 1 || p[0].kind != (asked[k]->type ? Token::Ident : Token::IntLit)) continue;
                        if (std::any_of(s.params.begin(), s.params.end(), [&](const Param& x) { return x.name == p[0].text; })) continue;
                        auto& c = choices[k];
                        if (std::none_of(c.begin(), c.end(), [&](const Token& t) { return same(t, p[0]); })) c.push_back(p[0]);
                    }
                }
            }
            combinations *= choices[k].size();
            if (combinations > 1024) throw ParseError{l, "a function template with too many cases"};
        }
        NameSet left = open;
        for (const Param* p : asked) left.erase(p->name);
        Toks out;
        for (size_t c = 0; c < combinations; ++c) {
            Bind b;
            size_t rest = c;
            for (size_t k = 0; k < asked.size(); ++k) {
                b[asked[k]->name] = {choices[k][rest % choices[k].size()]};
                rest /= choices[k].size();
            }
            Toks one;
            if (!resolve(decl, b, left, one)) continue;  // no such type: not one of the functions, as in C++
            append(out, header(left));
            append(out, one);
        }
        if (out.empty()) throw ParseError{why_at_, why_};
        return out;
    }

    // ---- objects of classes ----
    struct Object {
        const Class* c = nullptr;
        std::string prefix;  // "Strip<Vertex>::"
    };
    Toks member_params(const Class& c, const Bind& b, SrcLoc l) {
        Toks out;
        for (const Member& m : c.members) {
            if (!out.empty()) out.push_back(mark(",", l));
            if (!m.pointer()) out.push_back(named("thread", l));
            append(out, resolved(m.type, b));
            const bool array = !m.bounds.empty();
            if (!m.pointer() && array) out.push_back(mark("(", l));
            if (!m.pointer()) out.push_back(mark("&", l));
            out.push_back(named(m.name, l));
            if (!m.pointer() && array) out.push_back(mark(")", l));
            append(out, resolved(m.bounds, b));
        }
        return out;
    }
    // A member function's body: `this->x` is x, another member function gets the members handed on.
    Toks member_body(const Instance& f, const Toks& body) {
        Toks out;
        for (size_t i = 0; i < body.size(); ++i) {
            const Token& t = body[i];
            if (word(body, i, "this")) {
                if (!punct(body, i + 1, "->")) throw ParseError{t.loc, "'this' can only be followed by '->' here"};
                ++i;
                continue;
            }
            const bool own = t.kind == Token::Ident && !(i > 0 && (punct(body, i - 1, ".") || punct(body, i - 1, "::"))) && punct(body, i + 1, "(") &&
                             std::any_of(f.object->methods.begin(), f.object->methods.end(), [&](const Item& m) { return m.name == t.text; });
            if (!own) {
                out.push_back(t);
                continue;
            }
            method(Object{f.object, f.prefix}, t, "", punct(body, i + 2, ")"), out);
            ++i;
        }
        return out;
    }
    // `prefix::name(member, member, ...`: the call of a member function up to its own arguments.
    void method(const Object& o, const Token& name, const std::string& of, bool no_arguments, Toks& out) {
        out.push_back(named(o.prefix + std::string(name.text), name.loc));
        out.push_back(mark("(", name.loc));
        for (size_t i = 0; i < o.c->members.size(); ++i) {
            if (i) out.push_back(mark(",", name.loc));
            out.push_back(named(of + std::string(o.c->members[i].name), name.loc));
        }
        if (!no_arguments && !o.c->members.empty()) out.push_back(mark(",", name.loc));
    }

    Toks objects(const Toks& in) {
        Toks out;
        out.reserve(in.size());
        std::vector<std::map<std::string_view, Object>> scopes(1);
        std::set<size_t> index_ends;  // `]` of an operator[]
        const auto find = [&](std::string_view n) -> const Object* {
            for (auto s = scopes.rbegin(); s != scopes.rend(); ++s) {
                if (const auto o = s->find(n); o != s->end()) return &o->second;
            }
            return nullptr;
        };
        for (size_t i = 0; i < in.size(); ++i) {
            const Token& t = in[i];
            if (punct(in, i, "{")) scopes.emplace_back();
            if (punct(in, i, "}") && scopes.size() > 1) scopes.pop_back();
            if (index_ends.count(i)) {
                out.push_back(mark(")", t.loc));
                continue;
            }
            if (t.kind != Token::Ident || (i > 0 && (punct(in, i - 1, ".") || punct(in, i - 1, "->") || punct(in, i - 1, "::")))) {
                out.push_back(t);
                continue;
            }
            if (const auto c = classes_.find(t.text); c != classes_.end()) {
                size_t at = i + 1;
                std::vector<Toks> args;
                if (punct(in, at, "<") && !arguments(in, at, {}, {}, args)) throw ParseError{why_at_, why_};
                const bool made = at + 1 < in.size() && in[at].kind == Token::Ident && punct(in, at + 1, "(");
                const size_t end = made ? closing(in, at + 1) : 0;
                if (!made || !punct(in, end + 1, ";") || scopes.size() < 2) {
                    throw ParseError{t.loc, "class " + std::string(t.text) + ": only a local variable made with its constructor is supported"};
                }
                if (!out.empty() && out.back().text == "const") out.pop_back();
                Object o{&c->second, full_name(t.text, args) + "::"};
                construct(o, args, in[at], listed(cut(in, at + 2, end)), out);
                scopes.back()[in[at].text] = std::move(o);
                i = end + 1;
                continue;
            }
            const Object* o = find(t.text);
            if (!o) {
                out.push_back(t);
                continue;
            }
            const auto has = [&](std::string_view n) {
                return std::any_of(o->c->methods.begin(), o->c->methods.end(), [&](const Item& f) { return f.name == n; });
            };
            if (punct(in, i + 1, "[") && has(kIndex)) {
                Token f = t;
                f.text = kIndex;
                make(o->prefix + std::string(kIndex));
                method(*o, f, std::string(t.text) + ".", false, out);
                index_ends.insert(closing(in, i + 1));
                ++i;
                continue;
            }
            if (!punct(in, i + 1, ".") || i + 2 >= in.size()) {
                throw ParseError{t.loc, "'" + std::string(t.text) + "', an object of a class, can only have its members named"};
            }
            const Token& m = in[i + 2];
            const std::string of = std::string(t.text) + ".";
            if (punct(in, i + 3, "(") && has(m.text)) {
                make(o->prefix + std::string(m.text));
                method(*o, m, of, punct(in, i + 4, ")"), out);
                i += 3;
            } else if (std::any_of(o->c->members.begin(), o->c->members.end(), [&](const Member& x) { return x.name == m.text; })) {
                out.push_back(named(of + std::string(m.text), t.loc));
                i += 2;
            } else {
                throw ParseError{m.loc, "no member '" + std::string(m.text) + "' in " + o->prefix.substr(0, o->prefix.size() - 2)};
            }
        }
        return out;
    }

    // `this->x` in a constructor: the member, also where a parameter is named so.
    Toks with_members_of(const Toks& body, const std::string& of) {
        Toks out;
        for (size_t i = 0; i < body.size(); ++i) {
            if (!word(body, i, "this")) {
                out.push_back(body[i]);
                continue;
            }
            if (!punct(body, i + 1, "->") || i + 2 >= body.size()) throw ParseError{body[i].loc, "'this' can only be followed by '->' here"};
            out.push_back(named(of + std::string(body[i + 2].text), body[i].loc));
            i += 2;
        }
        return out;
    }

    // The variables of the object `var`.
    void construct(const Object& o, std::vector<Toks>& args, const Token& var, const std::vector<Toks>& values, Toks& out) {
        const Class& c = *o.c;
        const SrcLoc l = var.loc;
        Bind b;
        if (!bind_all(c.params, args, b, l)) throw ParseError{why_at_, why_};
        if (values.size() != c.ctor_params.size()) {
            throw ParseError{l, "the constructor of " + o.prefix.substr(0, o.prefix.size() - 2) + " takes " + std::to_string(c.ctor_params.size()) + " argument(s)"};
        }
        for (const Item& m : c.methods) {
            Instance& f = instances_[o.prefix + std::string(m.name)];
            if (f.items) continue;
            f.items = &c.methods;
            f.name = m.name;
            f.bind = b;
            f.object = &c;
            f.prefix = o.prefix;
        }
        const std::string of = std::string(var.text) + ".";
        const auto put = [&](const Toks& type, const std::string& name, const Toks& bounds) {
            for (Token t : type) {
                t.loc = l;
                out.push_back(t);
            }
            out.push_back(named(name, l));
            append(out, bounds);
        };
        // The members by their variables, the parameters by the arguments: one that is more than a name or a number is
        // evaluated once, into a variable.
        Bind inside = b;
        for (const Member& m : c.members) inside[m.name] = {named(of + std::string(m.name), l)};
        for (size_t i = 0; i < values.size(); ++i) {
            const Member& p = c.ctor_params[i];
            const bool reference = std::any_of(p.type.begin(), p.type.end(), [](const Token& t) { return t.text == "&"; });
            if (values[i].size() == 1 || reference) {
                inside[p.name] = values[i];
                continue;
            }
            const std::string name = of + "(" + std::string(p.name) + ")";
            put(resolved(p.type, b), name, {});
            out.push_back(mark("=", l));
            append(out, values[i]);
            out.push_back(mark(";", l));
            inside[p.name] = {named(name, l)};
        }
        for (const auto& [name, value] : c.inits) {
            if (std::none_of(c.members.begin(), c.members.end(), [&, n = name](const Member& m) { return m.name == n; })) {
                throw ParseError{l, "the constructor of " + o.prefix.substr(0, o.prefix.size() - 2) + " sets '" + std::string(name) + "', which is no member"};
            }
        }
        for (const Member& m : c.members) {
            const Toks type = resolved(m.type, b);
            put(type, of + std::string(m.name), resolved(m.bounds, b));
            if (const auto v = c.inits.find(m.name); v != c.inits.end()) {
                const Toks value = resolved(with_members_of(v->second, of), inside);
                const bool one = listed(value).size() == 1;
                out.push_back(mark("=", l));
                if (!one) out.push_back(mark("{", l));
                append(out, value);
                if (!one) out.push_back(mark("}", l));
            }
            out.push_back(mark(";", l));
        }
        if (!c.ctor_body.empty()) {
            out.push_back(mark("{", l));
            append(out, resolved(with_members_of(c.ctor_body, of), inside));
            out.push_back(mark("}", l));
        }
    }
};
