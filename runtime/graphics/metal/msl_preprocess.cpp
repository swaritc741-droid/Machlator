// MSL preprocessor (msl_preprocess.hpp).

#include "msl_preprocess.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "msl_lexer.hpp"

namespace machlator::gfx::metal::msl {
namespace {

// The text of a token lies in the source, or among the strings the Preprocessor made (Preprocessor::made).
struct PpTok {
    enum Kind : uint8_t { Ident, Number, Punct, Space, Literal };
    Kind kind = Punct;
    bool apart = false;  // a macro's expansion begins or ended right before it: never one token with what precedes it
    std::string_view text;
    std::vector<std::string_view> hide;  // macros that must not expand this token again (the macro's own expansion)
};

struct Macro {
    bool function_like = false;
    bool variadic = false;  // last parameter is '...', named __VA_ARGS__ in the body
    std::vector<std::string_view> params;
    std::vector<PpTok> body;
};

// Whether two tokens written without a space between them might be read as one.
bool would_join(char a, char b) {
    const auto word = [](char c) { return is_ident_char(c) || c == '.'; };
    const auto sign = [](char c) { return std::strchr("+-*/%<>=!&|^:.#", c) != nullptr; };
    return (word(a) && word(b)) || (sign(a) && sign(b));
}

// Whether a number begins at s[i]: a digit, or a point and a digit.
bool number_at(std::string_view s, size_t i) {
    return is_digit(s[i]) || (s[i] == '.' && i + 1 < s.size() && is_digit(s[i + 1]));
}
// Past the pp-number at s[i]: digits, letters, dots, and e+ / e- / p+ / p- exponent signs. quoted: it has a digit separator,
// 1'000, which is written 1000 from here on.
size_t number_end(std::string_view s, size_t i, bool& quoted) {
    size_t j = i + 1;
    for (; j < s.size(); ++j) {
        const char d = s[j], before = s[j - 1];
        if (is_ident_char(d) || d == '.') continue;
        if (d == '\'' && j + 1 < s.size() && is_ident_char(s[j + 1])) {
            quoted = true;
        } else if (!((d == '+' || d == '-') && (before == 'e' || before == 'E' || before == 'p' || before == 'P'))) {
            break;
        }
    }
    return j;
}
// Past the string or character literal at s[i]; it ends with the line at the latest.
size_t literal_end(std::string_view s, size_t i) {
    const size_t n = s.size();
    size_t j = i + 1;
    while (j < n && s[j] != s[i] && s[j] != '\n') {
        if (s[j] == '\\' && j + 1 < n) ++j;
        ++j;
    }
    return j < n && s[j] == s[i] ? j + 1 : j;
}

// The preprocessing tokens of a line (or a run of lines), one after the other. Newlines are Space tokens of their own.
struct PpLexer {
    std::string_view s;
    std::deque<std::string>& made;  // where a text that is not in `s` goes
    size_t at = 0;

    bool next(PpTok& t) {
        const size_t n = s.size(), i = at;
        if (i >= n) return false;
        const char c = s[i];
        size_t j = i + 1;
        bool quoted = false;
        t.hide.clear();
        t.apart = false;
        if (c == '\n') {
            t.kind = PpTok::Space;
        } else if (is_space(c)) {
            while (j < n && s[j] != '\n' && is_space(s[j])) ++j;
            t.kind = PpTok::Space;
        } else if (is_ident_start(c)) {
            while (j < n && is_ident_char(s[j])) ++j;
            t.kind = PpTok::Ident;
        } else if (number_at(s, i)) {
            j = number_end(s, i, quoted);
            t.kind = PpTok::Number;
        } else if (c == '"' || c == '\'') {
            j = literal_end(s, i);
            t.kind = PpTok::Literal;
        } else {
            static const char* const kTwo[] = {"##", "<<", ">>", "<=", ">=", "==", "!=", "&&", "||", "::", "->",
                                               "++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^="};
            t.kind = PpTok::Punct;
            if (i + 1 < n) {
                for (const char* p : kTwo) {
                    if (c == p[0] && s[i + 1] == p[1]) {
                        j = i + 2;
                        break;
                    }
                }
            }
        }
        t.text = s.substr(i, j - i);
        if (quoted) {
            std::string& own = made.emplace_back(t.text);
            std::erase(own, '\'');
            t.text = own;
        }
        at = j;
        return true;
    }
};

// Tokens to expand, the next one first: those put back in front, then those read, then what the lexer still has.
class PpQueue {
public:
    explicit PpQueue(PpLexer* more) : more_(more) {}
    explicit PpQueue(const std::vector<PpTok>& in) : read_(in) {}

    // Whether there is a token `k` places on.
    bool has(size_t k) {
        while (front_.size() + read_.size() - head_ <= k) {
            PpTok t;
            if (!more_ || !more_->next(t)) return false;
            read_.push_back(std::move(t));
        }
        return true;
    }
    // Only after has(k).
    PpTok& operator[](size_t k) { return k < front_.size() ? front_[front_.size() - 1 - k] : read_[head_ + k - front_.size()]; }
    PpTok take() {
        PpTok t = std::move((*this)[0]);
        drop(1);
        return t;
    }
    void drop(size_t n) {
        const size_t f = std::min(n, front_.size());
        front_.resize(front_.size() - f);
        head_ += n - f;
    }
    void put_back(std::vector<PpTok>&& toks) {
        for (size_t k = toks.size(); k-- > 0;) front_.push_back(std::move(toks[k]));
    }

private:
    PpLexer* more_ = nullptr;
    std::vector<PpTok> front_;  // in reverse
    std::vector<PpTok> read_;
    size_t head_ = 0;  // of read_: what is taken
};

class Preprocessor {
public:
    explicit Preprocessor(std::string& err) : err_(err) {}

    std::map<std::string_view, Macro> macros;  // changed by define() and #undef only
    std::deque<std::string> made;              // texts of tokens that are not in the source as they are

    std::vector<PpTok> tokens(std::string_view text) {
        std::vector<PpTok> out;
        PpLexer lexer{text, made};
        for (PpTok t; lexer.next(t);) out.push_back(std::move(t));
        return out;
    }

    bool fail(uint32_t line, uint32_t col, const std::string& msg) {
        if (err_.empty()) err_ = std::to_string(line) + ":" + std::to_string(col) + ": " + msg;
        return false;
    }
    bool failed() const { return !err_.empty(); }

    // Full macro expansion of a token list (rescanning, hide sets against recursion).
    bool expand(const std::vector<PpTok>& in, std::vector<PpTok>& out, uint32_t line) {
        PpQueue q(in);
        return expand(q, out, line);
    }
    bool expand(PpQueue& q, std::vector<PpTok>& out, uint32_t line) {
        int guard = 0;
        while (q.has(0)) {
            if (++guard > 2000000) return fail(line, 1, "macro expansion does not terminate");
            PpTok t = q.take();
            if (t.kind != PpTok::Ident) {
                out.push_back(std::move(t));
                continue;
            }
            auto it = macros.find(t.text);
            bool hidden = false;
            for (const auto& h : t.hide) hidden = hidden || h == t.text;
            if (it == macros.end() || hidden) {
                out.push_back(std::move(t));
                continue;
            }
            const Macro& m = it->second;
            std::vector<std::string_view> hide = t.hide;
            hide.push_back(t.text);
            std::vector<PpTok> repl;
            if (!m.function_like) {
                if (!substitute(m, {}, repl, line)) return false;
            } else {
                // Needs an argument list: '(' after optional whitespace (newlines included).
                size_t k = 0;
                while (q.has(k) && q[k].kind == PpTok::Space) ++k;
                if (!q.has(k) || q[k].text != "(") {
                    out.push_back(std::move(t));
                    continue;
                }
                std::vector<std::vector<PpTok>> args(1);
                int depth = 0;
                size_t j = k + 1;
                bool closed = false;
                uint32_t newlines = 0;
                for (size_t s = 0; s < k; ++s) newlines += q[s].text == "\n";
                for (; q.has(j); ++j) {
                    PpTok& a = q[j];
                    if (a.text == "\n") {
                        ++newlines;
                        a.text = " ";
                    }
                    if (a.kind == PpTok::Punct && a.text == "(") {
                        ++depth;
                    } else if (a.kind == PpTok::Punct && a.text == ")") {
                        if (depth == 0) {
                            closed = true;
                            break;
                        }
                        --depth;
                    } else if (a.kind == PpTok::Punct && a.text == "," && depth == 0) {
                        args.emplace_back();
                        continue;
                    }
                    args.back().push_back(a);
                }
                if (!closed) return fail(line, 1, "unterminated invocation of macro '" + std::string(t.text) + "'");
                q.drop(j + 1);
                if (m.params.empty() && args.size() == 1) {
                    bool blank = true;
                    for (const auto& a : args[0]) blank = blank && a.kind == PpTok::Space;
                    if (blank) args.clear();
                }
                if (m.variadic) {
                    // The arguments past the named ones form __VA_ARGS__, commas included; it may be empty.
                    const size_t named = m.params.size() - 1;
                    if (args.size() == named) args.emplace_back();
                    while (args.size() > m.params.size()) {
                        PpTok comma;
                        comma.kind = PpTok::Punct;
                        comma.text = ",";
                        auto& va = args[named];
                        va.push_back(comma);
                        va.insert(va.end(), args[named + 1].begin(), args[named + 1].end());
                        args.erase(args.begin() + static_cast<std::ptrdiff_t>(named + 1));
                    }
                }
                if (args.size() != m.params.size()) {
                    return fail(line, 1, "macro '" + std::string(t.text) + "' takes " + std::to_string(m.params.size()) +
                                             " arguments, " + std::to_string(args.size()) + " given");
                }
                if (!substitute(m, args, repl, line)) return false;
                // Newlines inside the arguments are kept after the expansion (line numbers stay aligned).
                for (uint32_t nl = 0; nl < newlines; ++nl) {
                    PpTok s;
                    s.kind = PpTok::Space;
                    s.text = "\n";
                    repl.push_back(s);
                }
            }
            for (auto& r : repl) {
                if (r.kind == PpTok::Ident) r.hide.insert(r.hide.end(), hide.begin(), hide.end());
            }
            if (!repl.empty()) repl.front().apart = true;
            if (q.has(0)) q[0].apart = true;
            q.put_back(std::move(repl));
        }
        return true;
    }

    // Appends the text with its macros expanded; newlines: how many ends of lines it wrote. Most of a source names no macro
    // and is copied as it is; from the name of one the tokens are read, until nothing waits to be expanded.
    bool expand_text(std::string_view s, std::string& out, uint32_t line, uint32_t& newlines) {
        const size_t n = s.size();
        PpLexer lexer{s, made};
        size_t from = 0, i = 0;  // [from, i): read and not copied yet
        while (i < n) {
            const char c = s[i];
            if (is_ident_start(c)) {
                size_t j = i + 1;
                while (j < n && is_ident_char(s[j])) ++j;
                const std::string_view word = s.substr(i, j - i);
                if (!may_be_macro(word) || macros.find(word) == macros.end()) {
                    i = j;
                    continue;
                }
                out.append(s, from, i - from);
                lexer.at = i;
                std::vector<PpTok> ex;
                PpQueue q(&lexer);
                if (!expand(q, ex, line)) return false;
                for (const PpTok& t : ex) {
                    // `x-LIMIT` with LIMIT defined as -1 is x - -1, not x--1.
                    if (t.apart && !out.empty() && !t.text.empty() && would_join(out.back(), t.text[0])) out += ' ';
                    out += t.text;
                    if (t.text == "\n") ++newlines;
                }
                from = i = lexer.at;
            } else if (number_at(s, i)) {
                bool quoted = false;
                const size_t j = number_end(s, i, quoted);
                if (quoted) {
                    out.append(s, from, i - from);
                    for (const char d : s.substr(i, j - i)) {
                        if (d != '\'') out += d;
                    }
                    from = j;
                }
                i = j;
            } else if (c == '"' || c == '\'') {
                i = literal_end(s, i);
            } else {
                newlines += c == '\n';
                ++i;
            }
        }
        out.append(s, from, n - from);
        return true;
    }

    bool define(const std::vector<PpTok>& toks, size_t i, uint32_t line) {
        while (i < toks.size() && toks[i].kind == PpTok::Space) ++i;
        if (i >= toks.size() || toks[i].kind != PpTok::Ident) return fail(line, 1, "#define without a macro name");
        const std::string_view name = toks[i].text;
        ++i;
        Macro m;
        if (i < toks.size() && toks[i].text == "(") {  // function-like: '(' right after the name
            m.function_like = true;
            ++i;
            bool expect_param = true;
            for (;; ++i) {
                if (i >= toks.size()) return fail(line, 1, "unterminated parameter list of macro '" + std::string(name) + "'");
                const PpTok& p = toks[i];
                if (p.kind == PpTok::Space) continue;
                if (p.text == ")") break;
                if (p.text == ",") {
                    expect_param = true;
                    continue;
                }
                // '...' (three '.' tokens): the arguments from here on are __VA_ARGS__ (ANGLE's texture macros).
                if (expect_param && p.text == "." && i + 2 < toks.size() && toks[i + 1].text == "." &&
                    toks[i + 2].text == ".") {
                    m.params.push_back("__VA_ARGS__");
                    m.variadic = true;
                    expect_param = false;
                    i += 2;
                    continue;
                }
                if (p.kind != PpTok::Ident || !expect_param || m.variadic) {
                    return fail(line, 1, "unsupported parameter '" + std::string(p.text) + "' of macro '" + std::string(name) + "'");
                }
                m.params.push_back(p.text);
                expect_param = false;
            }
            ++i;
        }
        while (i < toks.size() && toks[i].kind == PpTok::Space) ++i;
        size_t e = toks.size();
        while (e > i && toks[e - 1].kind == PpTok::Space) --e;
        for (size_t k = i; k < e; ++k) {
            PpTok t = toks[k];
            if (t.kind == PpTok::Space) {
                if (!m.body.empty() && m.body.back().kind == PpTok::Space) continue;
                t.text = " ";
            }
            m.body.push_back(std::move(t));
        }
        macros[name] = std::move(m);
        macro_lengths_[static_cast<unsigned char>(name[0]) & 127] |= uint64_t{1} << std::min<size_t>(name.size(), 63);
        return true;
    }

    // #if / #elif expression value.
    bool eval_condition(const std::vector<PpTok>& toks, size_t i, uint32_t line, int64_t& value) {
        std::vector<PpTok> pre;
        for (; i < toks.size(); ++i) {
            // __has_feature(x), __has_include(<x>), __has_attribute(x) ...: nothing beyond the language itself is promised.
            if (toks[i].kind == PpTok::Ident && toks[i].text.rfind("__has_", 0) == 0 && !macros.count(toks[i].text)) {
                size_t k = i + 1;
                while (k < toks.size() && toks[k].kind == PpTok::Space) ++k;
                if (k < toks.size() && toks[k].text == "(") {
                    for (int depth = 0; k < toks.size(); ++k) {
                        if (toks[k].text == "(") ++depth;
                        if (toks[k].text == ")" && --depth == 0) break;
                    }
                    if (k >= toks.size()) return fail(line, 1, std::string(toks[i].text) + "( without ')'");
                    PpTok r;
                    r.kind = PpTok::Number;
                    r.text = "0";
                    pre.push_back(r);
                    i = k;
                    continue;
                }
            }
            if (toks[i].kind == PpTok::Ident && toks[i].text == "defined") {
                size_t k = i + 1;
                while (k < toks.size() && toks[k].kind == PpTok::Space) ++k;
                bool paren = k < toks.size() && toks[k].text == "(";
                if (paren) {
                    ++k;
                    while (k < toks.size() && toks[k].kind == PpTok::Space) ++k;
                }
                if (k >= toks.size() || toks[k].kind != PpTok::Ident) return fail(line, 1, "defined without a name");
                PpTok r;
                r.kind = PpTok::Number;
                r.text = macros.count(toks[k].text) ? "1" : "0";
                if (paren) {
                    ++k;
                    while (k < toks.size() && toks[k].kind == PpTok::Space) ++k;
                    if (k >= toks.size() || toks[k].text != ")") return fail(line, 1, "defined( without ')'");
                }
                pre.push_back(r);
                i = k;
                continue;
            }
            pre.push_back(toks[i]);
        }
        std::vector<PpTok> ex;
        if (!expand(pre, ex, line)) return false;
        cond_.clear();
        for (auto& t : ex) {
            if (t.kind == PpTok::Space) continue;
            if (t.kind == PpTok::Ident) {  // identifiers left after expansion are 0 (true is 1, as in C++)
                t.kind = PpTok::Number;
                t.text = t.text == "true" ? "1" : "0";
            }
            cond_.push_back(t);
        }
        pos_ = 0;
        line_ = line;
        if (cond_.empty()) return fail(line, 1, "empty #if expression");
        value = ternary();
        if (failed()) return false;
        if (pos_ != cond_.size()) return fail(line, 1, "unexpected '" + std::string(cond_[pos_].text) + "' in #if expression");
        return true;
    }

private:
    std::string& err_;
    std::array<uint64_t, 128> macro_lengths_{};  // by first letter: how long the names of macros are, a bit each

    bool may_be_macro(std::string_view word) const {
        return (macro_lengths_[static_cast<unsigned char>(word[0]) & 127] >> std::min<size_t>(word.size(), 63) & 1) != 0;
    }
    std::vector<PpTok> cond_;
    size_t pos_ = 0;
    uint32_t line_ = 0;

    bool substitute(const Macro& m, const std::vector<std::vector<PpTok>>& args, std::vector<PpTok>& out,
                    uint32_t line) {
        auto param_index = [&](const PpTok& t) -> int {
            if (t.kind != PpTok::Ident) return -1;
            for (size_t p = 0; p < m.params.size(); ++p) {
                if (m.params[p] == t.text) return static_cast<int>(p);
            }
            return -1;
        };
        auto trimmed = [](const std::vector<PpTok>& a) {
            size_t b = 0, e = a.size();
            while (b < e && a[b].kind == PpTok::Space) ++b;
            while (e > b && a[e - 1].kind == PpTok::Space) --e;
            return std::vector<PpTok>(a.begin() + static_cast<std::ptrdiff_t>(b),
                                      a.begin() + static_cast<std::ptrdiff_t>(e));
        };
        const auto& body = m.body;
        bool apart = false;  // the next token of the body follows an argument or a pasted token
        auto next_non_space = [&](size_t k) {
            ++k;
            while (k < body.size() && body[k].kind == PpTok::Space) ++k;
            return k;
        };
        for (size_t k = 0; k < body.size(); ++k) {
            const PpTok& t = body[k];
            if (t.kind == PpTok::Punct && t.text == "#" && m.function_like) {  // stringification
                const size_t a = next_non_space(k);
                const int p = a < body.size() ? param_index(body[a]) : -1;
                if (p < 0) return fail(line, 1, "'#' is not followed by a macro parameter");
                std::string s = "\"";
                for (const auto& x : trimmed(args[static_cast<size_t>(p)])) {
                    if (x.kind == PpTok::Space) {
                        s += ' ';
                        continue;
                    }
                    for (char c : x.text) {
                        if (c == '"' || c == '\\') s += '\\';
                        s += c;
                    }
                }
                s += '"';
                PpTok r;
                r.kind = PpTok::Literal;
                r.text = made.emplace_back(std::move(s));
                out.push_back(r);
                k = a;
                continue;
            }
            if (t.kind == PpTok::Punct && t.text == "##") {
                // Paste the previous output token with the next body token (raw argument when it is a parameter).
                while (!out.empty() && out.back().kind == PpTok::Space) out.pop_back();
                const size_t a = next_non_space(k);
                if (out.empty() || a >= body.size()) return fail(line, 1, "'##' at the edge of a macro body");
                std::vector<PpTok> right;
                const int p = param_index(body[a]);
                if (p >= 0) {
                    right = trimmed(args[static_cast<size_t>(p)]);
                } else {
                    right.push_back(body[a]);
                }
                std::string joined(out.back().text);
                const size_t at = out.size() - 1;
                const bool was_apart = out.back().apart;
                out.pop_back();
                if (!right.empty()) {
                    joined += right.front().text;
                    right.erase(right.begin());
                }
                for (auto& r : tokens(made.emplace_back(std::move(joined)))) out.push_back(std::move(r));
                for (auto& r : right) out.push_back(std::move(r));
                if (at < out.size()) out[at].apart = was_apart;
                apart = true;
                k = a;
                continue;
            }
            const int p = param_index(t);
            if (p >= 0) {
                // Raw when the next token is '##', fully expanded otherwise.
                const size_t a = next_non_space(k);
                std::vector<PpTok> raw = trimmed(args[static_cast<size_t>(p)]);
                if (!raw.empty()) raw.front().apart = true;
                apart = true;
                if (a < body.size() && body[a].text == "##") {
                    out.insert(out.end(), raw.begin(), raw.end());
                    // An empty argument before '##' is a placemarker (C11 6.10.3.3): the paste joins the right side
                    // with nothing, not with the token before the parameter, and is not "at the edge of the body".
                    // An empty Punct, removed below. Until 2026-12-09: a false error or a wrong paste.
                    if (raw.empty()) out.push_back(PpTok{});
                } else {
                    std::vector<PpTok> ex;
                    if (!expand(raw, ex, line)) return false;
                    if (!ex.empty()) ex.front().apart = true;
                    out.insert(out.end(), ex.begin(), ex.end());
                }
                continue;
            }
            out.push_back(t);
            if (std::exchange(apart, false)) out.back().apart = true;
        }
        out.erase(std::remove_if(out.begin(), out.end(),
                                 [](const PpTok& x) { return x.kind == PpTok::Punct && x.text.empty(); }),
                  out.end());
        return true;
    }

    // #if expression grammar (C precedence), 64-bit signed arithmetic.
    const PpTok* peek() { return pos_ < cond_.size() ? &cond_[pos_] : nullptr; }
    bool accept(const char* p) {
        if (pos_ < cond_.size() && cond_[pos_].kind == PpTok::Punct && cond_[pos_].text == p) {
            ++pos_;
            return true;
        }
        return false;
    }
    int64_t ternary() {
        const int64_t c = logical_or();
        if (accept("?")) {
            const int64_t a = ternary();
            if (!accept(":")) {
                fail(line_, 1, "'?' without ':' in #if expression");
                return 0;
            }
            const int64_t b = ternary();
            return c ? a : b;
        }
        return c;
    }
    int64_t logical_or() {
        int64_t v = logical_and();
        while (accept("||")) {
            const int64_t r = logical_and();
            v = (v || r) ? 1 : 0;
        }
        return v;
    }
    int64_t logical_and() {
        int64_t v = bit_or();
        while (accept("&&")) {
            const int64_t r = bit_or();
            v = (v && r) ? 1 : 0;
        }
        return v;
    }
    int64_t bit_or() {
        int64_t v = bit_xor();
        while (accept("|")) v |= bit_xor();
        return v;
    }
    int64_t bit_xor() {
        int64_t v = bit_and();
        while (accept("^")) v ^= bit_and();
        return v;
    }
    int64_t bit_and() {
        int64_t v = equality();
        while (accept("&")) v &= equality();
        return v;
    }
    int64_t equality() {
        int64_t v = relational();
        for (;;) {
            if (accept("==")) {
                v = v == relational();
            } else if (accept("!=")) {
                v = v != relational();
            } else {
                return v;
            }
        }
    }
    int64_t relational() {
        int64_t v = shift();
        for (;;) {
            if (accept("<=")) {
                v = v <= shift();
            } else if (accept(">=")) {
                v = v >= shift();
            } else if (accept("<")) {
                v = v < shift();
            } else if (accept(">")) {
                v = v > shift();
            } else {
                return v;
            }
        }
    }
    int64_t shift() {
        int64_t v = additive();
        for (;;) {
            if (accept("<<")) {
                v = static_cast<int64_t>(static_cast<uint64_t>(v) << (additive() & 63));
            } else if (accept(">>")) {
                v >>= (additive() & 63);
            } else {
                return v;
            }
        }
    }
    int64_t additive() {
        int64_t v = multiplicative();
        for (;;) {
            if (accept("+")) {
                v += multiplicative();
            } else if (accept("-")) {
                v -= multiplicative();
            } else {
                return v;
            }
        }
    }
    int64_t multiplicative() {
        int64_t v = unary();
        for (;;) {
            const bool mul = accept("*");
            const bool div = !mul && accept("/");
            const bool mod = !mul && !div && accept("%");
            if (!mul && !div && !mod) return v;
            const int64_t r = unary();
            if ((div || mod) && r == 0) {  // `N != 0 && 10 / N > 2`: most likely the side that does not count
                v = 0;
                continue;
            }
            v = mul ? v * r : div ? v / r : v % r;
        }
    }
    int64_t unary() {
        if (accept("!")) return !unary();
        if (accept("~")) return ~unary();
        if (accept("-")) return -unary();
        if (accept("+")) return unary();
        return primary();
    }
    int64_t primary() {
        if (accept("(")) {
            const int64_t v = ternary();
            if (!accept(")")) fail(line_, 1, "missing ')' in #if expression");
            return v;
        }
        const PpTok* t = peek();
        if (t == nullptr || t->kind != PpTok::Number) {
            fail(line_, 1, t ? "unexpected '" + std::string(t->text) + "' in #if expression" : "truncated #if expression");
            return 0;
        }
        ++pos_;
        std::string_view s = t->text;
        while (!s.empty() && (s.back() == 'u' || s.back() == 'U' || s.back() == 'l' || s.back() == 'L')) s.remove_suffix(1);
        int base = 10;
        size_t b = 0;
        if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
            base = 16;
            b = 2;
        } else if (s.size() > 1 && s[0] == '0') {
            base = 8;
            b = 1;
        }
        uint64_t v = 0;
        for (size_t k = b; k < s.size(); ++k) {
            const char c = s[k] >= 'A' && s[k] <= 'Z' ? static_cast<char>(s[k] - 'A' + 'a') : s[k];
            int d = -1;
            if (c >= '0' && c <= '9') d = c - '0';
            if (c >= 'a' && c <= 'f') d = 10 + (c - 'a');
            if (d < 0 || d >= base) {
                fail(line_, 1, "invalid integer '" + std::string(t->text) + "' in #if expression");
                return 0;
            }
            v = v * static_cast<uint64_t>(base) + static_cast<uint64_t>(d);
        }
        return static_cast<int64_t>(v);
    }
};

// Comments become spaces. C splices lines before it removes comments, so a comment never ends a logical line: a line
// comment ending in a backslash goes on to the next line, and a block comment over several lines is one space in one
// logical line (`#define X a /* .. \n .. */ b` defines X as `a b`). Both keep their physical lines as "\\\n", which
// the line splicing in preprocess() joins (until 2026-12-09 the newlines were kept bare: the directive ended inside
// the comment, and the line after `// ... \` was compiled).
std::string strip_comments(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    size_t i = s.rfind("\xEF\xBB\xBF", 0) == 0 ? 3 : 0;  // a byte order mark
    const size_t n = s.size();
    while (i < n) {
        size_t plain = i;
        while (plain < n && s[plain] != '/' && s[plain] != '"' && s[plain] != '\'') ++plain;
        o.append(s, i, plain - i);
        i = plain;
        if (i == n) break;
        const char c = s[i];
        if (c == '\'' && i > 0 && is_digit(s[i - 1]) && i + 1 < n && is_ident_char(s[i + 1])) {
            o += c;  // 1'000
            ++i;
        } else if (c == '"' || c == '\'') {
            const size_t j = literal_end(s, i);
            o.append(s, i, j - i);
            i = j;
        } else if (c == '/' && i + 1 < n && s[i + 1] == '/') {
            o += ' ';
            while (i < n && s[i] != '\n') {
                // A backslash right before the newline (or "\r\n") continues the comment on the next line.
                const bool splice = s[i] == '\\' &&
                                    ((i + 1 < n && s[i + 1] == '\n') || (i + 2 < n && s[i + 1] == '\r' && s[i + 2] == '\n'));
                if (splice) {
                    i += s[i + 1] == '\r' ? 3 : 2;
                    o += "\\\n";
                    continue;
                }
                ++i;
            }
        } else if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            i += 2;
            o += ' ';
            while (i < n && !(s[i] == '*' && i + 1 < n && s[i + 1] == '/')) {
                if (s[i] == '\n') o += "\\\n";
                ++i;
            }
            i = i < n ? i + 2 : n;
        } else {
            o += c;
            ++i;
        }
    }
    return o;
}

}  // namespace

bool preprocess(const std::string& src, const std::vector<std::pair<std::string, std::string>>& predefs,
                std::string& out, std::string& err) {
    err.clear();
    out.clear();
    Preprocessor pp(err);
    for (const auto& [name, value] : predefs) {
        if (!pp.define(pp.tokens(pp.made.emplace_back(name + " " + value)), 0, 0)) return false;
    }
    // Logical lines: physical lines joined at a trailing backslash.
    struct Line {
        std::string_view text;
        uint32_t number = 0;    // 1-based first physical line
        uint32_t physical = 1;  // physical lines it spans
    };
    std::vector<Line> lines;
    const std::string text = strip_comments(src);
    std::deque<std::string> joined;  // lines of several physical ones
    {
        lines.reserve(static_cast<size_t>(std::count(text.begin(), text.end(), '\n')) + 1);
        size_t i = 0;
        uint32_t no = 1;
        while (i <= text.size()) {
            size_t e = text.find('\n', i);
            if (e == std::string::npos) e = text.size();
            std::string_view l = std::string_view(text).substr(i, e - i);
            if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
            if (!lines.empty() && !lines.back().text.empty() && lines.back().text.back() == '\\' &&
                lines.back().physical > 0 && lines.back().number + lines.back().physical == no) {
                Line& first = lines.back();
                if (first.physical == 1) joined.emplace_back(first.text);  // the last of them is this line's
                joined.back().pop_back();
                joined.back() += l;
                first.text = joined.back();
                ++first.physical;
            } else {
                lines.push_back({l, no, 1});
            }
            ++no;
            if (e == text.size()) break;
            i = e + 1;
        }
    }
    struct Cond {
        bool parent_active = true;
        bool taken = false;  // a branch of this #if was already active
        bool active = true;
        bool else_seen = false;
        uint32_t line = 0;
    };
    out.reserve(text.size() + text.size() / 8);
    std::vector<Cond> conds;
    auto active = [&] { return conds.empty() || conds.back().active; };
    std::string chunk;  // pending text lines, expanded together (a macro call may span lines)
    uint32_t chunk_lines = 0, chunk_first = 0;
    auto flush = [&]() -> bool {
        if (chunk_lines == 0) return true;
        uint32_t nl = 0;
        if (!pp.expand_text(chunk, out, chunk_first, nl)) return false;
        for (; nl < chunk_lines; ++nl) out += '\n';
        chunk.clear();
        chunk_lines = 0;
        return true;
    };
    for (const Line& l : lines) {
        size_t p = 0;
        while (p < l.text.size() && is_space(l.text[p])) ++p;
        const bool directive = p < l.text.size() && l.text[p] == '#';
        if (!directive) {
            if (active()) {
                if (chunk_lines == 0) chunk_first = l.number;
                chunk += l.text;
                for (uint32_t k = 0; k < l.physical; ++k) chunk += '\n';
                chunk_lines += l.physical;
            } else {
                if (!flush()) return false;
                out.append(l.physical, '\n');
            }
            continue;
        }
        if (!flush()) return false;
        const std::vector<PpTok> toks = pp.tokens(l.text.substr(p + 1));
        size_t i = 0;
        while (i < toks.size() && toks[i].kind == PpTok::Space) ++i;
        const std::string_view name = i < toks.size() ? toks[i].text : std::string_view();
        ++i;
        const uint32_t ln = l.number;
        const uint32_t col = static_cast<uint32_t>(p + 1);
        auto fail = [&](const std::string& m) {
            if (err.empty()) err = std::to_string(ln) + ":" + std::to_string(col) + ": " + m;
            return false;
        };
        if (name == "if" || name == "ifdef" || name == "ifndef") {
            Cond c;
            c.parent_active = active();
            c.line = ln;
            bool v = false;
            if (c.parent_active) {
                if (name == "if") {
                    int64_t x = 0;
                    if (!pp.eval_condition(toks, i, ln, x)) return false;
                    v = x != 0;
                } else {
                    while (i < toks.size() && toks[i].kind == PpTok::Space) ++i;
                    if (i >= toks.size() || toks[i].kind != PpTok::Ident) return fail("#" + std::string(name) + " without a name");
                    v = pp.macros.count(toks[i].text) != 0;
                    if (name == "ifndef") v = !v;
                }
            }
            c.active = c.parent_active && v;
            c.taken = c.active;
            conds.push_back(c);
        } else if (name == "elif") {
            if (conds.empty() || conds.back().else_seen) return fail("#elif without #if");
            Cond& c = conds.back();
            if (c.parent_active && !c.taken) {
                int64_t x = 0;
                if (!pp.eval_condition(toks, i, ln, x)) return false;
                c.active = x != 0;
                c.taken = c.active;
            } else {
                c.active = false;
            }
        } else if (name == "else") {
            if (conds.empty() || conds.back().else_seen) return fail("#else without #if");
            Cond& c = conds.back();
            c.else_seen = true;
            c.active = c.parent_active && !c.taken;
            c.taken = true;
        } else if (name == "endif") {
            if (conds.empty()) return fail("#endif without #if");
            conds.pop_back();
        } else if (!active()) {
            // Other directives inside an inactive branch are skipped unread.
        } else if (name == "define") {
            if (!pp.define(toks, i, ln)) return false;
        } else if (name == "undef") {
            while (i < toks.size() && toks[i].kind == PpTok::Space) ++i;
            if (i >= toks.size() || toks[i].kind != PpTok::Ident) return fail("#undef without a name");
            pp.macros.erase(toks[i].text);
        } else if (name == "include" || name == "pragma" || name == "line" || name.empty()) {
            // <metal_stdlib> and friends are built in; pragmas carry no meaning for the compiler.
        } else if (name == "error") {
            return fail("#error" + std::string(l.text.substr(std::min(l.text.size(), p + 6))));
        } else if (name == "warning") {
            // Not an error.
        } else {
            return fail("unsupported preprocessor directive #" + std::string(name));
        }
        out.append(l.physical, '\n');
    }
    if (!flush()) return false;
    if (!conds.empty()) {
        if (err.empty()) err = std::to_string(conds.back().line) + ":1: unterminated #if";
        return false;
    }
    return err.empty();
}

}  // namespace machlator::gfx::metal::msl
