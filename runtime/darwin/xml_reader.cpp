#include "xml_reader.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace machlator::xml {
namespace {

// A document whose entities stand for more than this is one of the "billion laughs" kind.
constexpr size_t kMostExpanded = 32u << 20;
constexpr int kDeepestEntity = 32;

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
bool begins_name(char c) {
    const auto u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || u == '_' || u == ':' || u >= 0x80;
}
bool in_name(char c) { return begins_name(c) || (c >= '0' && c <= '9') || c == '-' || c == '.'; }

size_t name_end(std::string_view t, size_t at) {
    if (at >= t.size() || !begins_name(t[at])) return at;
    while (at < t.size() && in_name(t[at])) ++at;
    return at;
}
size_t skip_space(std::string_view t, size_t at) {
    while (at < t.size() && is_space(t[at])) ++at;
    return at;
}
bool starts(std::string_view t, size_t at, std::string_view what) { return t.substr(at, what.size()) == what; }
// `t` from `at` on is a beginning of `what` and stops before its end.
bool may_become(std::string_view t, size_t at, std::string_view what) {
    const std::string_view have = t.substr(at);
    return have.size() < what.size() && what.substr(0, have.size()) == have;
}

// Every end of line as one '\n'.
std::string with_plain_lines(std::string_view t) {
    std::string out;
    out.reserve(t.size());
    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i] != '\r') {
            out += t[i];
        } else {
            out += '\n';
            if (i + 1 < t.size() && t[i + 1] == '\n') ++i;
        }
    }
    return out;
}

void put_utf8(std::string& out, uint32_t c) {
    if (c < 0x80) {
        out += static_cast<char>(c);
    } else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 63));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 63));
        out += static_cast<char>(0x80 | (c & 63));
    } else {
        out += static_cast<char>(0xF0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 63));
        out += static_cast<char>(0x80 | ((c >> 6) & 63));
        out += static_cast<char>(0x80 | (c & 63));
    }
}

// "#65" / "#x41": the character, 0 for none an XML document may hold.
uint32_t numbered(std::string_view name) {
    const bool hex = name.size() > 1 && name[1] == 'x';
    uint32_t c = 0;
    size_t i = hex ? 2 : 1;
    if (i >= name.size()) return 0;
    for (; i < name.size(); ++i) {
        const char d = name[i];
        int v = -1;
        if (d >= '0' && d <= '9') v = d - '0';
        else if (hex && d >= 'a' && d <= 'f') v = d - 'a' + 10;
        else if (hex && d >= 'A' && d <= 'F') v = d - 'A' + 10;
        if (v < 0) return 0;
        c = c * (hex ? 16u : 10u) + static_cast<uint32_t>(v);
        if (c > 0x10FFFF) return 0;
    }
    const bool good = c == 9 || c == 10 || c == 13 || (c >= 0x20 && c < 0xD800) || (c >= 0xE000 && c != 0xFFFE && c != 0xFFFF);
    return good ? c : 0;
}

// lt, gt, amp, quot, apos.
char predefined(std::string_view name) {
    if (name == "lt") return '<';
    if (name == "gt") return '>';
    if (name == "amp") return '&';
    if (name == "quot") return '"';
    if (name == "apos") return '\'';
    return 0;
}

// name = "value" inside an XML declaration. False: not there.
bool pseudo_attribute(std::string_view decl, std::string_view name, std::string& value) {
    for (size_t at = 0; (at = decl.find(name, at)) != std::string_view::npos; at += name.size()) {
        if (at > 0 && !is_space(decl[at - 1])) continue;
        size_t p = skip_space(decl, at + name.size());
        if (p >= decl.size() || decl[p] != '=') continue;
        p = skip_space(decl, p + 1);
        if (p >= decl.size() || (decl[p] != '"' && decl[p] != '\'')) continue;
        const size_t end = decl.find(decl[p], p + 1);
        if (end == std::string_view::npos) return false;
        value.assign(decl.substr(p + 1, end - p - 1));
        return true;
    }
    return false;
}

bool same_letters(std::string_view a, std::string_view b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return (x | 0x20) == (y | 0x20); });
}

}  // namespace

Reader::Reader(Events& to, const char* encoding) : to_(to), forced_(encoding ? encoding : "") {}

Reader::Got Reader::fail(Error e) {
    if (error_ == Error::kNone) error_ = e;
    return Got::kError;
}

// The code set of the document: named by the program, by a byte order mark, by the shape of the first characters or by
// the XML declaration. False: not to be told yet (or an error).
bool Reader::choose_encoding(bool last) {
    std::string name = forced_;
    const auto byte = [&](size_t i) { return i < raw_.size() ? static_cast<unsigned char>(raw_[i]) : 0x100; };
    if (name.empty() || same_letters(name, "utf-16")) {
        if (raw_.size() < 4 && !last) return false;
        if (byte(0) == 0xFF && byte(1) == 0xFE) {
            name = "UTF-16LE";
            raw_.erase(0, 2);
        } else if (byte(0) == 0xFE && byte(1) == 0xFF) {
            name = "UTF-16BE";
            raw_.erase(0, 2);
        } else if (byte(0) != 0 && byte(1) == 0) {
            name = "UTF-16LE";
        } else if (byte(0) == 0 && byte(1) != 0) {
            name = "UTF-16BE";
        } else if (byte(0) == 0xEF && byte(1) == 0xBB && byte(2) == 0xBF) {
            name = "UTF-8";
            raw_.erase(0, 3);
        } else {
            name = "UTF-8";
            if (starts(raw_, 0, "<?xml") && (raw_.size() == 5 || is_space(raw_[5]))) {
                const size_t end = raw_.find("?>");
                if (end == std::string::npos && !last) return false;
                std::string said;
                if (end != std::string::npos && pseudo_attribute(std::string_view(raw_).substr(5, end - 5), "encoding", said)) {
                    // A document that could be read this far as single bytes is not in UTF-16, whatever it says.
                    if (!said.empty() && !same_letters(said, "utf-16")) name = said;
                }
            } else if (!last && may_become(raw_, 0, "<?xml")) {
                return false;
            }
        }
    } else if (byte(0) == 0xEF && byte(1) == 0xBB && byte(2) == 0xBF && same_letters(name, "utf-8")) {
        raw_.erase(0, 3);
    }
    if (!same_letters(name, "utf-8") && !same_letters(name, "utf8")) {
        converter_ = charset::Converter::open("UTF-8", name.c_str());
        if (!converter_) {
            fail(Error::kUnknownEncoding);
            return false;
        }
    }
    encoding_known_ = true;
    return true;
}

// Bytes into buf_. False: an error.
bool Reader::decode(const char* bytes, size_t n, bool last) {
    raw_.append(bytes, n);
    if (!encoding_known_ && !choose_encoding(last)) return error_ == Error::kNone;
    if (!converter_) {
        buf_ += raw_;
        raw_.clear();
        return true;
    }
    char* in = raw_.data();
    size_t left = raw_.size();
    while (left > 0) {
        char out[4096];
        char* o = out;
        size_t room = sizeof(out);
        const size_t before = left;
        errno = 0;
        const size_t r = converter_->convert(&in, &left, &o, &room);
        const int why = r == static_cast<size_t>(-1) ? errno : 0;
        buf_.append(out, sizeof(out) - room);
        if (why == EILSEQ) {
            fail(Error::kInvalidToken);
            return false;
        }
        if (why == EINVAL || (why != 0 && why != E2BIG) || (why == E2BIG && before == left && room == sizeof(out))) break;
    }
    raw_.erase(0, raw_.size() - left);
    if (last && !raw_.empty()) {
        fail(Error::kPartialChar);
        return false;
    }
    return true;
}

// The place of the next thing told, with its line and column.
void Reader::move_to(size_t pos) {
    for (size_t i = at_; i < pos; ++i) {
        const char c = buf_[i];
        if (c == '\n' || (c == '\r' && !(i + 1 < buf_.size() && buf_[i + 1] == '\n'))) {
            ++line_;
            column_ = 0;
        } else if ((static_cast<unsigned char>(c) & 0xC0) != 0x80 && c != '\r') {
            ++column_;
        }
    }
    at_ = pos;
}
uint64_t Reader::line() const { return line_; }
uint64_t Reader::column() const { return column_; }

bool Reader::feed(const char* bytes, size_t n, bool last) {
    if (finished_) return fail(Error::kFinished) != Got::kError;
    if (error_ != Error::kNone) return false;
    if (suspended_) return fail(Error::kSuspended) != Got::kError;
    last_ = last;
    if (!decode(bytes, n, last)) return false;
    return run(last);
}

bool Reader::stop(bool resumable) {
    if (stopped_ || (resumable && suspended_)) return false;
    (resumable ? suspended_ : stopped_) = true;
    return true;
}

bool Reader::resume() {
    if (!suspended_) return fail(Error::kNotSuspended) != Got::kError;
    suspended_ = false;
    return run(last_);
}

bool Reader::run(bool last) {
    if (last && !encoding_known_ && error_ == Error::kNone && raw_.empty()) encoding_known_ = true;
    Source s{buf_, pos_, last, true};
    while (s.pos < s.text.size()) {
        move_to(s.pos);
        const Got got = step(s);
        pos_ = s.pos;
        if (stopped_) {
            error_ = Error::kNone;
            fail(Error::kAborted);
            return false;
        }
        if (got == Got::kError) return false;
        if (suspended_) return true;
        if (got == Got::kMore) {
            if (!last) break;
            // What began and does not end.
            const std::string_view rest = s.text.substr(s.pos);
            fail(starts(rest, 0, "<![CDATA[") ? Error::kUnclosedCdataSection : Error::kUnclosedToken);
            return false;
        }
    }
    move_to(pos_);
    if (last) {
        if (!had_root_ || !open_.empty()) {
            fail(Error::kNoElements);
            return false;
        }
        finished_ = true;
        return true;
    }
    // What was read goes, once it is worth moving the rest.
    if (pos_ > 65536 || pos_ == buf_.size()) {
        buf_.erase(0, pos_);
        dropped_ += pos_;
        pos_ = at_ = 0;
    }
    return true;
}

// One thing of the document: a tag, a comment, a stretch of text ... s.pos stands behind it when it was told.
Reader::Got Reader::step(Source& s) {
    const std::string_view t = s.text;
    const size_t p = s.pos;
    const bool inside = !open_.empty();
    if (t[p] != '<') {
        if (inside) return t[p] == '&' ? reference(s) : character_data(s);
        const size_t e = skip_space(t, p);
        if (e == p) return fail(had_root_ ? Error::kJunkAfterDocElement : Error::kSyntax);
        any_ = true;
        s.pos = e;
        return Got::kDone;
    }
    if (p + 1 >= t.size()) return Got::kMore;
    const char c = t[p + 1];
    if (c == '?') return instruction(s);
    if (c == '/') return inside ? end_tag(s) : fail(had_root_ ? Error::kJunkAfterDocElement : Error::kInvalidToken);
    if (c == '!') {
        if (starts(t, p, "<!--")) {
            const size_t end = t.find("--", p + 4);
            if (end == std::string_view::npos || end + 2 >= t.size()) return Got::kMore;
            if (t[end + 2] != '>') return fail(Error::kInvalidToken);
            any_ = true;
            s.pos = end + 3;
            to_.comment(with_plain_lines(t.substr(p + 4, end - p - 4)).c_str());
            return Got::kDone;
        }
        if (inside && starts(t, p, "<![CDATA[")) {
            const size_t end = t.find("]]>", p + 9);
            if (end == std::string_view::npos) return Got::kMore;
            s.pos = end + 3;
            to_.cdata(true);
            if (halted()) return Got::kDone;
            if (end > p + 9) tell_text(with_plain_lines(t.substr(p + 9, end - p - 9)));
            if (halted()) return Got::kDone;
            to_.cdata(false);
            return Got::kDone;
        }
        if (!inside && !had_root_ && starts(t, p, "<!DOCTYPE")) return doctype(s);
        if (may_become(t, p, "<!--") || (inside && may_become(t, p, "<![CDATA[")) || (!inside && may_become(t, p, "<!DOCTYPE"))) {
            return Got::kMore;
        }
        return fail(!inside && !had_root_ ? Error::kSyntax : Error::kInvalidToken);
    }
    if (!begins_name(c)) return fail(Error::kInvalidToken);
    if (!inside && had_root_) return fail(Error::kJunkAfterDocElement);
    return start_tag(s);
}

Reader::Got Reader::start_tag(Source& s) {
    const std::string_view t = s.text;
    size_t p = s.pos + 1;
    // To the end of the tag first: a '>' inside a value does not end it.
    char quote = 0;
    size_t end = p;
    for (; end < t.size(); ++end) {
        const char c = t[end];
        if (quote) {
            if (c == quote) quote = 0;
            if (c == '<') return fail(Error::kInvalidToken);
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '>') {
            break;
        } else if (c == '<') {
            return fail(Error::kInvalidToken);
        }
    }
    if (end >= t.size()) return Got::kMore;
    const bool empty = t[end - 1] == '/';
    const std::string_view tag = t.substr(0, empty ? end - 1 : end);
    size_t e = name_end(tag, p);
    const std::string name(tag.substr(p, e - p));
    std::vector<std::string> words;
    for (;;) {
        p = skip_space(tag, e);
        if (p >= tag.size()) break;
        if (p == e) return fail(Error::kInvalidToken);  // no space before the attribute
        e = name_end(tag, p);
        if (e == p) return fail(Error::kInvalidToken);
        std::string key(tag.substr(p, e - p));
        p = skip_space(tag, e);
        if (p >= tag.size() || tag[p] != '=') return fail(Error::kInvalidToken);
        p = skip_space(tag, p + 1);
        if (p >= tag.size() || (tag[p] != '"' && tag[p] != '\'')) return fail(Error::kInvalidToken);
        e = tag.find(tag[p], p + 1);
        if (e == std::string_view::npos) return fail(Error::kInvalidToken);
        for (size_t i = 0; i < words.size(); i += 2) {
            if (words[i] == key) return fail(Error::kDuplicateAttribute);
        }
        std::string value;
        if (!add_value(value, tag.substr(p + 1, e - p - 1), 0)) return Got::kError;
        words.push_back(std::move(key));
        words.push_back(std::move(value));
        ++e;
    }
    s.pos = end + 1;
    any_ = had_root_ = true;
    attribute_text_ = std::move(words);
    attribute_list_.clear();
    for (const std::string& w : attribute_text_) attribute_list_.push_back(w.c_str());
    attribute_words_ = static_cast<int>(attribute_list_.size());
    attribute_list_.push_back(nullptr);
    open_.push_back(name);
    to_.start_element(name.c_str(), attribute_list_.data());
    if (empty) {
        // Told even when the handler asked to stop for a while: the tag is one thing, as in expat.
        if (!stopped_) to_.end_element(name.c_str());
        open_.pop_back();
    }
    return Got::kDone;
}

Reader::Got Reader::end_tag(Source& s) {
    const std::string_view t = s.text;
    const size_t p = s.pos + 2;
    const size_t end = t.find('>', p);
    if (end == std::string_view::npos) return Got::kMore;
    const size_t e = name_end(t.substr(0, end), p);
    if (e == p || skip_space(t.substr(0, end), e) != end) return fail(Error::kInvalidToken);
    if (t.substr(p, e - p) != open_.back()) return fail(Error::kTagMismatch);
    const std::string name = std::move(open_.back());
    open_.pop_back();
    s.pos = end + 1;
    to_.end_element(name.c_str());
    return Got::kDone;
}

Reader::Got Reader::instruction(Source& s) {
    const std::string_view t = s.text;
    const size_t p = s.pos + 2;
    const size_t end = t.find("?>", p);
    if (end == std::string_view::npos) return Got::kMore;
    const size_t e = name_end(t.substr(0, end), p);
    if (e == p) return fail(Error::kInvalidToken);
    const std::string target(t.substr(p, e - p));
    const std::string_view data = t.substr(e, end - e);
    if (!data.empty() && !is_space(data[0])) return fail(Error::kInvalidToken);
    if (same_letters(target, "xml")) {
        if (any_ || !s.document || target != "xml") return fail(Error::kMisplacedXmlPi);
        std::string version, encoding, alone;
        const bool has_version = pseudo_attribute(data, "version", version);
        const bool has_encoding = pseudo_attribute(data, "encoding", encoding);
        const bool has_alone = pseudo_attribute(data, "standalone", alone);
        any_ = true;
        s.pos = end + 2;
        to_.declaration(has_version ? version.c_str() : nullptr, has_encoding ? encoding.c_str() : nullptr,
                        !has_alone ? -1 : alone == "yes" ? 1 : 0);
        return Got::kDone;
    }
    any_ = true;
    s.pos = end + 2;
    to_.instruction(target.c_str(), with_plain_lines(data.substr(skip_space(data, 0))).c_str());
    return Got::kDone;
}

Reader::Got Reader::doctype(Source& s) {
    const std::string_view t = s.text;
    size_t p = s.pos + 9;
    // To its '>': quotes, comments and the part in brackets may hold others.
    size_t end = p, open = 0, close = 0;
    char quote = 0;
    for (; end < t.size(); ++end) {
        const char c = t[end];
        if (quote) {
            if (c == quote) quote = 0;
        } else if (starts(t, end, "<!--")) {
            const size_t done = t.find("-->", end + 4);
            if (done == std::string_view::npos) return Got::kMore;
            end = done + 2;
        } else if (open && !close && starts(t, end, "<?")) {
            const size_t done = t.find("?>", end + 2);
            if (done == std::string_view::npos) return Got::kMore;
            end = done + 1;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '[' && !open) {
            open = end;
        } else if (c == ']' && open && !close) {
            close = end;
        } else if (c == '>' && (!open || close)) {
            break;
        }
    }
    if (end >= t.size()) return Got::kMore;
    if (had_doctype_ || p >= t.size() || !is_space(t[p])) return fail(Error::kSyntax);
    const std::string_view head = t.substr(0, open ? open : end);
    p = skip_space(head, p);
    size_t e = name_end(head, p);
    if (e == p) return fail(Error::kSyntax);
    const std::string name(head.substr(p, e - p));
    std::string ids[2];
    int n_ids = 0;
    p = skip_space(head, e);
    const bool is_public = starts(head, p, "PUBLIC"), is_system = starts(head, p, "SYSTEM");
    if (is_public || is_system) {
        p = skip_space(head, p + 6);
        while (n_ids < (is_public ? 2 : 1) && p < head.size() && (head[p] == '"' || head[p] == '\'')) {
            e = head.find(head[p], p + 1);
            if (e == std::string_view::npos) return fail(Error::kSyntax);
            ids[n_ids++].assign(head.substr(p + 1, e - p - 1));
            p = skip_space(head, e + 1);
        }
        if (n_ids == 0) return fail(Error::kSyntax);
    }
    if (p < head.size()) return fail(Error::kSyntax);
    any_ = had_doctype_ = true;
    s.pos = end + 1;
    const char* const system_id = is_public ? (n_ids > 1 ? ids[1].c_str() : nullptr) : (is_system ? ids[0].c_str() : nullptr);
    to_.doctype(name.c_str(), system_id, is_public ? ids[0].c_str() : nullptr, open != 0);
    if (open) entities_of(t.substr(open + 1, close - open - 1));
    if (!halted()) to_.doctype_end();
    return Got::kDone;
}

// <!ENTITY name "text"> of the internal subset. Parameter entities, entities in other files and the declarations of
// elements and attributes are passed over: nothing here checks a document against its type.
void Reader::entities_of(std::string_view t) {
    for (size_t p = 0; p < t.size();) {
        if (starts(t, p, "<!--")) {
            const size_t e = t.find("-->", p);
            if (e == std::string_view::npos) return;
            p = e + 3;
        } else if (starts(t, p, "<?")) {
            const size_t e = t.find("?>", p);
            if (e == std::string_view::npos) return;
            p = e + 2;
        } else if (starts(t, p, "<!")) {
            size_t e = p;
            char quote = 0;
            for (; e < t.size() && (quote || t[e] != '>'); ++e) {
                if (quote ? t[e] == quote : (t[e] == '"' || t[e] == '\'')) quote = quote ? 0 : t[e];
            }
            const std::string_view d = t.substr(p, e - p);
            if (starts(d, 0, "<!ENTITY") && d.size() > 8 && is_space(d[8])) {
                const size_t a = skip_space(d, 8), b = name_end(d, a), q = skip_space(d, b);
                if (b > a && q < d.size() && (d[q] == '"' || d[q] == '\'')) {
                    const size_t z = d.find(d[q], q + 1);
                    if (z != std::string_view::npos) {
                        // Characters given by number are put in now, everything else where the entity is used.
                        const std::string raw = with_plain_lines(d.substr(q + 1, z - q - 1));
                        std::string value;
                        for (size_t i = 0; i < raw.size(); ++i) {
                            const size_t semi = raw[i] == '&' && i + 1 < raw.size() && raw[i + 1] == '#' ? raw.find(';', i) : std::string::npos;
                            const uint32_t c = semi != std::string::npos ? numbered(std::string_view(raw).substr(i + 1, semi - i - 1)) : 0;
                            if (c) {
                                put_utf8(value, c);
                                i = semi;
                            } else {
                                value += raw[i];
                            }
                        }
                        entities_.emplace(std::string(d.substr(a, b - a)), std::move(value));  // the first one counts
                    }
                }
            }
            p = e + 1;
        } else {
            ++p;
        }
    }
}

bool Reader::tell_text(std::string_view t) {
    // The count of a text handler is an int.
    constexpr size_t kMost = 1u << 20;
    while (!t.empty()) {
        size_t n = std::min(t.size(), kMost);
        while (n < t.size() && n > 1 && (static_cast<unsigned char>(t[n]) & 0xC0) == 0x80) --n;
        to_.text(t.data(), static_cast<int>(n));
        t.remove_prefix(n);
        if (stopped_) return false;
    }
    return true;
}

Reader::Got Reader::character_data(Source& s) {
    const std::string_view t = s.text;
    size_t e = t.find_first_of("<&", s.pos);
    if (e == std::string_view::npos) {
        e = t.size();
        if (!s.whole) {
            // The beginning of "]]>", of a line's end or of a character stays for the next bytes.
            if (e > s.pos && t[e - 1] == '\r') --e;
            size_t brackets = 0;
            while (brackets < 2 && e - brackets > s.pos && t[e - 1 - brackets] == ']') ++brackets;
            e -= brackets;
            size_t tail = 0;
            while (tail < 3 && e - tail > s.pos && (static_cast<unsigned char>(t[e - 1 - tail]) & 0xC0) == 0x80) ++tail;
            if (e - tail > s.pos) {
                const auto lead = static_cast<unsigned char>(t[e - 1 - tail]);
                const size_t wants = lead >= 0xF0 ? 3 : lead >= 0xE0 ? 2 : lead >= 0xC0 ? 1 : 0;
                if (tail < wants) e -= tail + 1;
            }
            if (e == s.pos) return Got::kMore;
        }
    }
    const std::string_view piece = t.substr(s.pos, e - s.pos);
    if (piece.find("]]>") != std::string_view::npos) return fail(Error::kInvalidToken);
    s.pos = e;
    if (piece.find('\r') == std::string_view::npos) {
        tell_text(piece);
    } else {
        tell_text(with_plain_lines(piece));
    }
    return Got::kDone;
}

Reader::Got Reader::reference(Source& s) {
    const std::string_view t = s.text;
    const size_t p = s.pos + 1;
    size_t end = p;
    if (end < t.size() && t[end] == '#') ++end;
    while (end < t.size() && in_name(t[end])) ++end;
    if (end >= t.size()) return s.whole ? fail(Error::kInvalidToken) : Got::kMore;
    if (t[end] != ';' || end == p) return fail(Error::kInvalidToken);
    const std::string name(t.substr(p, end - p));
    s.pos = end + 1;
    if (name[0] == '#') {
        const uint32_t c = numbered(name);
        if (!c) return fail(Error::kBadCharRef);
        std::string text;
        put_utf8(text, c);
        tell_text(text);
        return Got::kDone;
    }
    if (const char c = predefined(name)) {
        tell_text(std::string_view(&c, 1));
        return Got::kDone;
    }
    const auto it = entities_.find(name);
    if (it == entities_.end()) return fail(Error::kUndefinedEntity);
    if (std::find(expanding_.begin(), expanding_.end(), name) != expanding_.end()) return fail(Error::kRecursiveEntityRef);
    expanded_ += it->second.size();
    if (expanded_ > kMostExpanded || expanding_.size() >= kDeepestEntity) return fail(Error::kNoMemory);
    // Its text is a piece of the document: tags in it count, and begin and end inside it. It is told as a whole.
    const size_t depth = open_.size();
    const std::string text = it->second;
    expanding_.push_back(name);
    Source inner{text, 0, true, false};
    Got got = Got::kDone;
    while (inner.pos < inner.text.size() && !stopped_ && got == Got::kDone) {
        got = step(inner);
        if (got == Got::kDone && open_.size() < depth) got = fail(Error::kAsyncEntity);
    }
    expanding_.pop_back();
    if (stopped_) return Got::kDone;
    if (got == Got::kMore) return fail(Error::kUnclosedToken);
    if (got == Got::kError) return got;
    return open_.size() == depth ? Got::kDone : fail(Error::kAsyncEntity);
}

// An attribute's value: white space as spaces, references as what they stand for.
bool Reader::add_value(std::string& out, std::string_view raw, int depth) {
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n') continue;
        if (c != '&') {
            out += is_space(c) ? ' ' : c;
            continue;
        }
        const size_t end = raw.find(';', i);
        if (end == std::string_view::npos || end == i + 1) return fail(Error::kInvalidToken) != Got::kError;
        const std::string name(raw.substr(i + 1, end - i - 1));
        i = end;
        if (name[0] == '#') {
            const uint32_t u = numbered(name);
            if (!u) return fail(Error::kBadCharRef) != Got::kError;
            put_utf8(out, u);
        } else if (const char p = predefined(name)) {
            out += p;
        } else {
            const auto it = entities_.find(name);
            if (it == entities_.end()) return fail(Error::kUndefinedEntity) != Got::kError;
            expanded_ += it->second.size();
            if (expanded_ > kMostExpanded) return fail(Error::kNoMemory) != Got::kError;
            if (depth >= kDeepestEntity) return fail(Error::kRecursiveEntityRef) != Got::kError;
            if (it->second.find('<') != std::string::npos) return fail(Error::kInvalidToken) != Got::kError;
            if (!add_value(out, it->second, depth + 1)) return false;
        }
    }
    return true;
}

const char* Reader::error_text(int code) {
    switch (code) {
        case 1: return "out of memory";
        case 2: return "syntax error";
        case 3: return "no element found";
        case 4: return "not well-formed (invalid token)";
        case 5: return "unclosed token";
        case 6: return "partial character";
        case 7: return "mismatched tag";
        case 8: return "duplicate attribute";
        case 9: return "junk after document element";
        case 11: return "undefined entity";
        case 12: return "recursive entity reference";
        case 13: return "asynchronous entity";
        case 14: return "reference to invalid character number";
        case 17: return "XML or text declaration not at start of entity";
        case 18: return "unknown encoding";
        case 20: return "unclosed CDATA section";
        case 33: return "parser suspended";
        case 34: return "parser not suspended";
        case 35: return "parsing aborted";
        case 36: return "parsing finished";
        default: return nullptr;
    }
}

}  // namespace machlator::xml
