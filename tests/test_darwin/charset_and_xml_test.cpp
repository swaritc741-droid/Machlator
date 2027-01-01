// Tests of runtime/darwin/charset.cpp (conversions for iconv) and xml_reader.cpp (what expat tells a program).
// Plain C++ without the runtime: run_locale_and_blocks_test.py builds it with glibc and with Android's library.
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "darwin/charset.hpp"
#include "darwin/xml_reader.hpp"

using machlator::charset::Converter;
namespace xml = machlator::xml;

static int failures = 0, checks = 0;
static void check(const std::string& what, bool ok) {
    ++checks;
    if (ok) return;
    ++failures;
    std::printf("FAIL %s\n", what.c_str());
}

// --- charset ----------------------------------------------------------------------------------------------------------
struct Converted {
    size_t result = 0;
    int error = 0;
    std::string out;
    size_t left = 0;
};
static Converted convert(const char* to, const char* from, std::string in, size_t room = 4096) {
    Converted c;
    auto cv = Converter::open(to, from);
    if (!cv) {
        c.error = -1;
        return c;
    }
    std::string out(room, '\0');
    char *ip = in.data(), *op = out.data();
    size_t il = in.size(), ol = out.size();
    errno = 0;
    c.result = cv->convert(&ip, &il, &op, &ol);
    c.error = c.result == static_cast<size_t>(-1) ? errno : 0;
    c.out = out.substr(0, out.size() - ol);
    c.left = il;
    return c;
}
static std::string u32le(std::initializer_list<uint32_t> cs) {
    std::string s;
    for (uint32_t c : cs) {
        for (int i = 0; i < 4; ++i) s += static_cast<char>(c >> (8 * i));
    }
    return s;
}

static void test_charset() {
    // What Borderlands 2 does with the engine's names
    Converted c = convert("CP1252", "UTF-32LE", u32le({'P', 'a', 'c', 'k', 'a', 'g', 'e', 0x20AC, 0xE9}));
    check("UTF-32LE to CP1252", c.error == 0 && c.out == "Package\x80\xE9" && c.left == 0);
    c = convert("UTF-32LE", "CP1252", "a\x80");
    check("CP1252 to UTF-32LE, no byte order mark", c.error == 0 && c.out == u32le({'a', 0x20AC}));
    for (const char* name : {"WINDOWS-1252", "ISO-8859-1", "ISO8859-15", "LATIN1", "MACINTOSH", "CP437", "KOI8-R", "UTF-8", "US-ASCII", ""}) {
        check(std::string("known set ") + name, Converter::open("UTF-8", name) != nullptr);
    }
    check("an unknown set is refused", !Converter::open("UTF-8", "NO-SUCH-SET") && !Converter::open("NO-SUCH-SET", "UTF-8"));
    c = convert("UTF-8", "KOI8-R", "\xF0\xD2\xC9");
    check("KOI8-R to UTF-8", c.out == "\xD0\x9F\xD1\x80\xD0\xB8");
    // A character the set lacks
    c = convert("ISO-8859-1", "UTF-8", "a\xE2\x82\xACz");
    check("a character outside the set is EILSEQ, the text before it is done", c.error == EILSEQ && c.out == "a" && c.left == 4);
    c = convert("ISO-8859-1//TRANSLIT", "UTF-8", "a\xE2\x82\xACz");
    check("//TRANSLIT goes on", c.error == 0 && c.out.size() >= 3 && c.out.front() == 'a' && c.out.back() == 'z');
    c = convert("ISO-8859-1//IGNORE", "UTF-8", "a\xE2\x82\xACz");
    check("//IGNORE leaves it out", c.out == "az" && c.left == 0);
    // Input that stops inside a character, output that is too small
    c = convert("UTF-16LE", "UTF-8", "a\xE2\x82");
    check("a cut character is EINVAL", c.error == EINVAL && c.left == 2 && c.out == std::string("a\0", 2));
    c = convert("UTF-32LE", "UTF-8", "abc", 8);
    check("no more room is E2BIG", c.error == E2BIG && c.left == 1 && c.out == u32le({'a', 'b'}));
    c = convert("UTF-8", "UTF-16LE", std::string("\x3D\xD8\x00\xDE", 4));
    check("a pair of UTF-16", c.error == 0 && c.out == "\xF0\x9F\x98\x80");
    // Every byte of each single-byte set and back
    for (const char* name : {"CP1250", "CP1251", "CP1252", "CP1253", "CP1254", "CP1257", "ISO-8859-2", "ISO-8859-5", "MACINTOSH", "CP850", "CP866"}) {
        bool same = true;
        for (int b = 1; b < 256; ++b) {
            const Converted there = convert("UTF-8", name, std::string(1, static_cast<char>(b)));
            if (there.error != 0) continue;  // a place the set leaves empty
            const Converted back = convert(name, "UTF-8", there.out);
            same = same && back.error == 0 && back.out == std::string(1, static_cast<char>(b));
        }
        check(std::string("there and back: ") + name, same);
    }
}

// --- XML --------------------------------------------------------------------------------------------------------------
struct Told final : xml::Events {
    std::string log;
    xml::Reader* reader = nullptr;
    std::string stop_at;
    bool resumable = false;
    void piece(const std::string& s) { log += s; }
    void start_element(const char* name, const char** a) override {
        piece(std::string("<") + name);
        for (; *a; a += 2) piece(std::string(" ") + a[0] + "=" + a[1]);
        piece(">");
        if (reader && stop_at == name) reader->stop(resumable);
    }
    void end_element(const char* name) override { piece(std::string("</") + name + ">"); }
    void text(const char* s, int n) override { piece(std::string(s, static_cast<size_t>(n))); }
    void comment(const char* s) override { piece(std::string("{c:") + s + "}"); }
    void instruction(const char* t, const char* d) override { piece(std::string("{?") + t + ":" + d + "}"); }
    void cdata(bool b) override { piece(b ? "{cdata}" : "{/cdata}"); }
    void declaration(const char* v, const char* e, int s) override {
        piece(std::string("{xml ") + (v ? v : "-") + " " + (e ? e : "-") + " " + std::to_string(s) + "}");
    }
    void doctype(const char* n, const char*, const char*, bool subset) override { piece(std::string("{doctype ") + n + (subset ? " [" : "") + "}"); }
    void doctype_end() override { piece("{/doctype}"); }
};
struct Read {
    std::string log;
    xml::Error error = xml::Error::kNone;
    uint64_t line = 0;
};
static Read read(const std::string& doc, size_t chunk = 0, const char* encoding = nullptr) {
    Told t;
    xml::Reader r(t, encoding);
    bool good = true;
    if (chunk == 0) {
        good = r.feed(doc.data(), doc.size(), true);
    } else {
        for (size_t i = 0; good && i < doc.size(); i += chunk) good = r.feed(doc.data() + i, std::min(chunk, doc.size() - i), false);
        if (good) good = r.feed("", 0, true);
    }
    return {t.log, good ? xml::Error::kNone : r.error(), r.line()};
}

static void test_xml() {
    const std::string doc =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE GUILayout [ <!ENTITY who \"wor&#108;d\"> <!ELEMENT a (b)> ]>\n"
        "<!-- a layout -->\n"
        "<GUILayout>\r\n"
        "  <Window Type='Frame' Name=\"A &amp; B\">\n"
        "    <Property Name=\"Text\" Value=\"&lt;hello&gt; &who;&#33;\"/>\n"
        "    <![CDATA[1 < 2 && 3]]>text &who; &quot;&#x41;&quot;\n"
        "  </Window>\n"
        "  <?go on now?>\n"
        "</GUILayout>\n";
    const std::string told =
        "{xml 1.0 UTF-8 -1}{doctype GUILayout [}{/doctype}{c: a layout }<GUILayout>\n  <Window Type=Frame Name=A & B>\n    "
        "<Property Name=Text Value=<hello> world!></Property>\n    {cdata}1 < 2 && 3{/cdata}text world \"A\"\n  </Window>\n  "
        "{?go:on now}\n</GUILayout>";
    const Read whole = read(doc);
    check("a whole document", whole.error == xml::Error::kNone && whole.log == told);
    if (whole.log != told) std::printf("got:\n%s\n", whole.log.c_str());
    for (size_t chunk : {1, 2, 3, 5, 7, 16, 61}) {
        const Read r = read(doc, chunk);
        check("the same in pieces of " + std::to_string(chunk), r.error == xml::Error::kNone && r.log == told);
    }
    // The document's own encoding, one the program names, and byte order marks
    check("encoding of the document", read("<?xml version='1.0' encoding='windows-1252'?><a>\xE9</a>").log == "{xml 1.0 windows-1252 -1}<a>\xC3\xA9</a>");
    check("encoding named by the program", read("<a>\xE9</a>", 0, "ISO-8859-1").log == "<a>\xC3\xA9</a>");
    check("UTF-8 with a byte order mark", read("\xEF\xBB\xBF<a/>").log == "<a></a>");
    std::string wide("\xFF\xFE", 2);
    for (const char ch : std::string("<a b='c'>d</a>")) {
        wide += ch;
        wide += '\0';
    }
    check("UTF-16 with a byte order mark", read(wide).log == "<a b=c>d</a>" && read(wide, 3).log == "<a b=c>d</a>");
    // Errors: the numbers and the line programs print
    const struct {
        const char *what, *doc;
        xml::Error error;
        uint64_t line;
    } bad[] = {
        {"tags that do not match", "<a>\n<b>\n</a>", xml::Error::kTagMismatch, 3},
        {"nothing at all", "", xml::Error::kNoElements, 1},
        {"an open element at the end", "<a>\n<b/>", xml::Error::kNoElements, 2},
        {"a second root", "<a/><b/>", xml::Error::kJunkAfterDocElement, 1},
        {"an attribute twice", "<a x='1' x='2'/>", xml::Error::kDuplicateAttribute, 1},
        {"an entity nobody declared", "<a>&nbsp;</a>", xml::Error::kUndefinedEntity, 1},
        {"a bare ampersand", "<a>1 & 2</a>", xml::Error::kInvalidToken, 1},
        {"a value without quotes", "<a x=1/>", xml::Error::kInvalidToken, 1},
        {"the declaration in the middle", "<a><?xml version='1.0'?></a>", xml::Error::kMisplacedXmlPi, 1},
        {"a CDATA section without an end", "<a><![CDATA[xx", xml::Error::kUnclosedCdataSection, 1},
        {"a tag without an end", "<a><b x='1'", xml::Error::kUnclosedToken, 1},
        {"an entity made of itself", "<!DOCTYPE a [<!ENTITY e 'x&e;'>]><a>&e;</a>", xml::Error::kRecursiveEntityRef, 1},
        {"an encoding nobody knows", "<?xml version='1.0' encoding='no-such'?><a/>", xml::Error::kUnknownEncoding, 1},
    };
    for (const auto& b : bad) {
        const Read r = read(b.doc);
        check(std::string(b.what) + " (whole)", r.error == b.error && r.line == b.line);
        const Read p = read(b.doc, 1);
        check(std::string(b.what) + " (byte by byte)", p.error == b.error);
        if (r.error != b.error || r.line != b.line || p.error != b.error) {
            std::printf("  got %d on line %llu, byte by byte %d\n", static_cast<int>(r.error), static_cast<unsigned long long>(r.line), static_cast<int>(p.error));
        }
        check(std::string(b.what) + ": has a text", xml::Reader::error_text(static_cast<int>(b.error)) != nullptr);
    }
    // Entities that grow without end are refused, not expanded
    std::string bomb = "<!DOCTYPE a [<!ENTITY e0 'xxxxxxxxxx'>";
    for (int i = 1; i < 12; ++i) {
        bomb += "<!ENTITY e" + std::to_string(i) + " '";
        for (int k = 0; k < 10; ++k) bomb += "&e" + std::to_string(i - 1) + ";";
        bomb += "'>";
    }
    bomb += "]><a>&e11;</a>";
    check("entities that grow without end", read(bomb).error != xml::Error::kNone);

    // Stopping out of a handler
    Told t;
    xml::Reader r(t, nullptr);
    t.reader = &r;
    t.stop_at = "b";
    t.resumable = true;
    const std::string d = "<a><b/>x</a>";
    check("a stop to go on later", r.feed(d.data(), d.size(), true) && r.suspended() && t.log.find('x') == std::string::npos);
    check("and on", r.resume() && !r.suspended() && t.log == "<a><b></b>x</a>");
    Told t2;
    xml::Reader r2(t2, nullptr);
    t2.reader = &r2;
    t2.stop_at = "b";
    check("a stop for good", !r2.feed(d.data(), d.size(), true) && r2.error() == xml::Error::kAborted && t2.log.find('x') == std::string::npos);
    check("nothing is read after the end", !r.feed("<c/>", 4, true) && r.error() == xml::Error::kFinished);
}

int main() {
    test_charset();
    test_xml();
    std::printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
