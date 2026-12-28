// The "game" of the libc++ bridge test: ordinary C++ built against libc++ headers set up as Apple's are (namespace __1,
// alternate string layout, Darwin's mbstate_t and ctype bits; see run_libcxx_test.py). Everything these headers leave
// undefined is an import that only the bridge answers.
#include <cerrno>
#undef ENOTEMPTY
#define ENOTEMPTY 66  // Darwin's: std::errc below takes it

#include <any>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <locale>
#include <regex>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

static_assert(sizeof(std::string) == 24 && sizeof(std::wstring) == 24);
static_assert(sizeof(std::mbstate_t) == 128);
static_assert(sizeof(std::streampos) == 136);
static_assert(std::ctype_base::space == 0x4000 && sizeof(std::ctype_base::mask) == 4);

namespace {

int g_failed = 0;
int g_checks = 0;

#define CHECK(x)                                          \
    do {                                                  \
        ++g_checks;                                       \
        if (!(x)) {                                       \
            ++g_failed;                                   \
            printf("  FAILED line %d: %s\n", __LINE__, #x); \
        }                                                 \
    } while (0)

// Keeps the compiler from evaluating a string at compile time or keeping it in registers.
template <typename T>
T& opaque(T& v) {
    asm volatile("" : : "r"(&v) : "memory");
    return v;
}

void test_wstring() {
    std::wstring s;
    for (int i = 0; i < 1000; ++i) opaque(s).push_back(static_cast<wchar_t>(L'a' + i % 26));
    CHECK(s.size() == 1000 && s[0] == L'a' && s[999] == static_cast<wchar_t>(L'a' + 999 % 26));
    CHECK(opaque(s).find(L'c') == 2);
    CHECK(opaque(s).find(L'c', 3) == 28);
    CHECK(opaque(s).rfind(L'a') == 988);
    CHECK(opaque(s).find(L'#') == std::wstring::npos);

    std::wstring t = L"abcd";  // four characters: still in the object
    CHECK(opaque(t).size() == 4 && t == L"abcd");
    opaque(t).append(L"efgh");
    CHECK(t == L"abcdefgh");
    opaque(t).append(3, L'!');
    CHECK(t == L"abcdefgh!!!");
    opaque(t).insert(0, L">>");
    CHECK(t == L">>abcdefgh!!!");
    opaque(t).insert(2, 2, L'-');
    CHECK(t == L">>--abcdefgh!!!");
    opaque(t).insert(t.begin() + 1, L'|');
    CHECK(t == L">|>--abcdefgh!!!");
    opaque(t).erase(0, 5);
    CHECK(t == L"abcdefgh!!!");
    opaque(t).replace(1, 2, L"[a longer piece than before, so it grows]");
    CHECK(t == L"a[a longer piece than before, so it grows]defgh!!!");
    opaque(t).replace(1, 41, L"x");
    CHECK(t == L"axdefgh!!!");
    opaque(t).append(t);  // the source is the string itself, and the buffer moves
    CHECK(t == L"axdefgh!!!axdefgh!!!");
    opaque(t).insert(1, t.c_str());
    CHECK(t.size() == 40 && t.substr(0, 4) == L"aaxd");
    t = t.c_str() + 30;  // assignment from its own tail
    CHECK(t.size() == 10);
    t = L'z';
    CHECK(t == L"z");
    std::wstring u(t, 0, 1), v(t);
    CHECK(u == v && v.compare(L"z") == 0 && v.compare(L"y") > 0 && v.compare(L"zz") < 0);
    v = s;
    CHECK(v == s && v.substr(10, 5) == s.substr(10, 5));
    v.resize(3);
    CHECK(opaque(v).size() == 3);
    v.resize(6, L'.');
    CHECK(v == L"abc...");
    bool thrown = false;
    try {
        (void)opaque(v).at(6);
    } catch (const std::out_of_range&) {
        thrown = true;
    }
    CHECK(thrown);

    CHECK(std::to_wstring(-42) == L"-42" && std::to_wstring(18446744073709551615ull) == L"18446744073709551615");
    CHECK(std::to_wstring(1.5f) == L"1.500000");
    size_t used = 0;
    CHECK(std::stoi(std::wstring(L"123abc"), &used) == 123 && used == 3);
    CHECK(std::stof(std::wstring(L"2.5")) == 2.5f);
    CHECK(std::stoull(std::wstring(L"ffffffffffffffff"), nullptr, 16) == 18446744073709551615ull);
    thrown = false;
    try {
        std::stoi(std::wstring(L"none"));
    } catch (const std::invalid_argument&) {
        thrown = true;
    }
    CHECK(thrown);
}

// insert(at, other, from, n) as a library function: the headers here do without it, those of older Xcodes do not (Hytale).
std::string& insert_part(std::string*, size_t at, const std::string& other, size_t from, size_t n) __asm__(
    "_ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6insertEmRKS5_mm");

void test_insert() {
    std::string s = "abcdef";
    const std::string digits = "12345";
    insert_part(&s, 2, digits, 1, 3);  // a part of another string
    CHECK(s == "ab234cdef");
    insert_part(&s, 9, digits, 3, std::string::npos);
    CHECK(s == "ab234cdef45");
    insert_part(&s, 1, s, 5, 100);  // of the string itself, and it outgrows the object
    CHECK(s == "acdef45b234cdef45");
    CHECK(&insert_part(&s, 0, s, 0, s.size()) == &s);
    CHECK(s == "acdef45b234cdef45acdef45b234cdef45");
    int thrown = 0;
    for (const auto& [at, from] : {std::pair<size_t, size_t>{35, 0}, {0, 6}}) {
        try {
            insert_part(&s, at, digits, from, 1);
        } catch (const std::out_of_range&) {
            ++thrown;
        }
    }
    CHECK(thrown == 2 && s.size() == 34);
}

void test_regex() {
    const std::wregex w(L"^(\\w+)\\s*=\\s*([[:digit:]]+)$");  // what ended the game: use_facet<collate<wchar_t>>
    std::wsmatch wm;
    const std::wstring line = L"stash_tab  = 1204";
    CHECK(std::regex_match(line, wm, w));
    CHECK(wm.size() == 3 && wm[1].str() == L"stash_tab" && wm[2].str() == L"1204");
    CHECK(!std::regex_match(std::wstring(L"stash tab = 12"), w));

    const std::regex c("(\\d+)\\.(\\d+)\\.(\\d+)([[:alpha:]]*)");
    std::smatch m;
    const std::string version = "Path 3.28.0c";
    CHECK(std::regex_search(version, m, c));
    CHECK(m.size() == 5 && m[1].str() == "3" && m[2].str() == "28" && m[4].str() == "c");
    CHECK(std::regex_match(std::string("HeLLo"), std::regex("hello", std::regex::icase)));
    CHECK(std::regex_replace(std::string("a  b \t c"), std::regex("\\s+"), "_") == "a_b_c");
    const std::wregex dots(L"a.c");
    CHECK(std::regex_match(std::wstring(L"abc"), dots) && !std::regex_match(std::wstring(L"a\nc"), dots));
    CHECK(std::regex_match(std::string("-"), std::regex("[[.hyphen.]]")));
    CHECK(std::regex_match(std::string("e"), std::regex("[[=e=]]")));
    CHECK(std::regex_match(std::string("m"), std::regex("[k-p]", std::regex::collate)));
}

void test_narrow_streams() {
    std::istringstream in("first  second\tthird 42 0.5");
    std::string a, b, c;
    int n = 0;
    double d = 0;
    in >> a >> b >> c >> n >> d;
    CHECK(a == "first" && b == "second" && c == "third" && n == 42 && d == 0.5);
    std::ostringstream out;
    out << "v" << 7 << ' ' << std::hex << 255 << ' ' << std::setw(4) << std::setfill('0') << 10;
    CHECK(out.str() == "v7 ff 000a");
}

void test_wide_streams() {
    std::wostringstream out;
    out << L"a " << 12 << L' ' << 2.5 << L' ' << true << L' ' << 7u << L' ' << 9ll;
    CHECK(out.str() == L"a 12 2.5 1 7 9");
    out << std::endl;
    CHECK(out.str().back() == L'\n');

    std::wstringstream io(L"alpha beta 17 3.25\nnext line");
    std::wstring a, b, rest;
    int n = 0;
    float f = 0;
    io >> a >> b >> n >> f;
    CHECK(a == L"alpha" && b == L"beta" && n == 17 && f == 3.25f);
    CHECK(io.peek() == L'\n');
    io.ignore(1);
    std::getline(io, rest);
    CHECK(rest == L"next line" && io.eof());
    io.clear();
    io.seekg(6);  // the game's own basic_stringbuf<wchar_t>::seekpos, with Darwin's fpos
    CHECK(io.tellg() == std::streampos(6));
    io >> a;
    CHECK(a == L"beta");
    io.seekg(-4, std::ios::end);
    wchar_t tail[5] = {};
    io.read(tail, 4);
    CHECK(io.gcount() == 4 && std::wstring(tail) == L"line");
    io.seekg(1000);
    CHECK(io.fail());
    std::wstringstream copy;
    copy << io.rdbuf();
    std::wistringstream words(L"  one,two");
    words >> std::ws;
    CHECK(words.get() == L'o');
    std::wstring hex;
    std::wistringstream(L"ff") >> std::hex >> n;
    CHECK(n == 255);
}

// A stream buffer of the game under a char stream: seekg / tellg reach its overrides.
struct MemoryBuf : std::streambuf {
    MemoryBuf(char* p, size_t n) { setg(p, p, p + n); }
    pos_type seekoff(off_type off, std::ios_base::seekdir way, std::ios_base::openmode) override {
        char* base = way == std::ios_base::beg ? eback() : way == std::ios_base::cur ? gptr() : egptr();
        if (base + off < eback() || base + off > egptr()) return pos_type(off_type(-1));
        setg(eback(), base + off, egptr());
        return pos_type(gptr() - eback());
    }
    pos_type seekpos(pos_type p, std::ios_base::openmode m) override { return seekoff(off_type(p), std::ios_base::beg, m); }
};

void test_custom_buffer() {
    char text[] = "0123456789";
    MemoryBuf buf(text, 10);
    std::istream in(&buf);
    in.seekg(0, std::ios::end);
    CHECK(in.tellg() == std::streampos(10));
    in.seekg(4);
    CHECK(in.get() == '4' && in.tellg() == std::streampos(5));
    in.seekg(99);
    CHECK(in.fail());
}

void test_locale() {
    const auto& ct = std::use_facet<std::ctype<char>>(std::locale());
    CHECK(ct.is(std::ctype_base::space, ' ') && !ct.is(std::ctype_base::space, 'a'));
    CHECK(ct.is(std::ctype_base::alnum, '7') && ct.is(std::ctype_base::upper, 'Q') && ct.toupper('q') == 'Q');
    const auto& cw = std::use_facet<std::ctype<wchar_t>>(std::locale());
    CHECK(cw.is(std::ctype_base::digit, L'5') && !cw.is(std::ctype_base::digit, L'x') && cw.widen('k') == L'k');
    std::ctype_base::mask m[2] = {};
    const wchar_t pair[] = L"A ";
    cw.is(pair, pair + 2, m);
    CHECK((m[0] & std::ctype_base::upper) && (m[1] & std::ctype_base::space) && !(m[1] & std::ctype_base::upper));
    const auto& np = std::use_facet<std::numpunct<char>>(std::locale());
    CHECK(np.truename() == "true" && np.falsename() == "false" && np.grouping().empty() && np.decimal_point() == '.');
    const auto& nw = std::use_facet<std::numpunct<wchar_t>>(std::locale());
    CHECK(nw.truename() == L"true" && nw.thousands_sep() == L',');
    const std::string key = "some key that is too long for the inline buffer";
    const auto& co = std::use_facet<std::collate<char>>(std::locale());
    CHECK(co.transform(key.data(), key.data() + key.size()) == key);
    const char ab[] = "ab";
    CHECK(co.compare(ab, ab + 1, ab + 1, ab + 2) < 0);
    CHECK(std::isalpha(L'z', std::locale()) && std::tolower(L'Z', std::locale()) == L'z');

    const std::locale german("de_DE.UTF-8");  // a Mac has it, Android does not
    CHECK(std::use_facet<std::ctype<wchar_t>>(german).is(std::ctype_base::alpha, L'a'));
    bool refused = false;
    try {
        std::locale bad("no such locale");
    } catch (const std::runtime_error&) {
        refused = true;
    }
    CHECK(refused);
    // A facet the game got back from the locale goes into a new one.
    const std::locale mixed = std::locale().combine<std::ctype<char>>(german);
    std::istringstream in("x y");
    in.imbue(mixed);
    std::string a, b;
    in >> a >> b;
    CHECK(a == "x" && b == "y");

    std::tm tm{};
    std::wistringstream date(L"2026-12-14");
    date >> std::get_time(&tm, L"%Y-%m-%d");
    CHECK(!date.fail() && tm.tm_year == 126 && tm.tm_mon == 11 && tm.tm_mday == 14);
}

void test_errors() {
    try {
        throw std::system_error(std::error_code(2, std::generic_category()), std::string("opening a file"));
    } catch (const std::exception& e) {
        CHECK(std::string(e.what()).find("opening a file") == 0);
    }
    bool caught = false;
    try {
        throw std::overflow_error("too much");
    } catch (const std::runtime_error& e) {
        caught = std::string(e.what()) == "too much";
    }
    CHECK(caught && std::uncaught_exceptions() == 0);
    caught = false;
    std::any any = 5;
    try {
        (void)std::any_cast<std::string>(opaque(any));
    } catch (const std::bad_any_cast&) {
        caught = true;
    }
    CHECK(caught);

    // Numbers and texts are Darwin's; a category of the game's own answers with the game's std::string.
    const std::error_code full(66, std::system_category());
    CHECK(full == std::errc::directory_not_empty && full.message() == "Directory not empty");
    CHECK(full.default_error_condition() == std::errc::directory_not_empty);
    CHECK(std::generic_category().message(66) == "Directory not empty");
    CHECK(std::make_error_condition(std::errc::directory_not_empty).message() == "Directory not empty");
    CHECK(std::string(std::system_category().name()) == "system");
    CHECK(std::error_code(5000, std::system_category()).message().find("unspecified") == 0);
    struct Own : std::error_category {
        const char* name() const noexcept override { return "own"; }
        std::string message(int ev) const override { return "the game's own text, too long for the short form, " + std::to_string(ev); }
    };
    static const Own own;
    try {
        throw std::system_error(std::error_code(7, own), "loading");
    } catch (const std::system_error& e) {
        CHECK(std::string(e.what()) == "loading: the game's own text, too long for the short form, 7");
        CHECK(e.code().value() == 7 && e.code().category() == own && e.code().message() == own.message(7));
    }
}

void test_files(const char* dir) {
    const std::filesystem::path p = std::filesystem::path(dir) / "Content.ggpk.part";
    CHECK(p.extension() == ".part" && std::filesystem::path("/a/.hidden").extension().empty());
    const auto space = std::filesystem::space(dir);
    CHECK(space.capacity > 0 && space.available <= space.capacity);
    const auto t = std::filesystem::last_write_time(dir);
    const auto now = std::filesystem::file_time_type::clock::now();
    CHECK(t <= now && now - t < std::chrono::hours(24 * 365));

    namespace fs = std::filesystem;
    const fs::path base = fs::path(dir) / "a folder of the file system test";
    CHECK(fs::create_directory(base) && !fs::create_directory(base) && fs::is_empty(base));
    CHECK(fs::create_directories(base / "one" / "two") && fs::create_directory(base / "empty", base));
    std::ofstream(base / "one" / "save.tmp") << "0123456789";
    std::ofstream(base / "one" / "two" / "deep.txt") << "x";
    std::error_code ec;

    CHECK(!fs::remove(base / "one", ec) && ec.value() == 66 && ec == std::errc::directory_not_empty);
    CHECK(ec.message() == "Directory not empty");
    CHECK(!fs::remove(base / "nothing", ec) && !ec);
    CHECK(fs::file_size(base / "nothing", ec) == static_cast<std::uintmax_t>(-1));
    CHECK(ec == std::errc::no_such_file_or_directory && ec.category() == std::generic_category());
    bool caught = false;
    try {
        fs::remove(base / "one");
    } catch (const fs::filesystem_error& e) {
        const std::string what = e.what();
        caught = e.path1() == base / "one" && e.path2().empty() && e.code() == std::errc::directory_not_empty &&
                 what.find("Directory not empty") != std::string::npos && what.find("save") == std::string::npos;
        const fs::filesystem_error copy = e;
        CHECK(copy.path1() == e.path1() && std::string(copy.what()) == what);
    }
    CHECK(caught);
    caught = false;
    try {
        throw fs::filesystem_error("the game's own", base, std::make_error_code(std::errc::directory_not_empty));
    } catch (const std::system_error& e) {
        caught = std::string(e.what()).find("the game's own") != std::string::npos && e.code().value() == 66;
    }
    CHECK(caught);

    fs::rename(base / "one" / "save.tmp", base / "one" / "save.dat");
    CHECK(!fs::exists(base / "one" / "save.tmp") && fs::file_size(base / "one" / "save.dat") == 10);
    fs::resize_file(base / "one" / "save.dat", 4);
    CHECK(fs::file_size(base / "one" / "save.dat") == 4);
    fs::permissions(base / "one" / "save.dat", fs::perms::owner_read | fs::perms::owner_write);
    CHECK(fs::status(base / "one" / "save.dat").permissions() == (fs::perms::owner_read | fs::perms::owner_write));
    fs::last_write_time(base / "one" / "save.dat", t - std::chrono::hours(1));
    CHECK(fs::last_write_time(base / "one" / "save.dat") == t - std::chrono::hours(1));
    fs::create_hard_link(base / "one" / "save.dat", base / "hard");
    CHECK(fs::hard_link_count(base / "hard") == 2 && fs::equivalent(base / "hard", base / "one" / "save.dat"));
    fs::create_symlink("one/save.dat", base / "soft");
    fs::copy_symlink(base / "soft", base / "soft2");
    CHECK(fs::read_symlink(base / "soft2") == "one/save.dat");
    fs::directory_entry entry(base / "hard");
    CHECK(entry.is_regular_file() && entry.file_size() == 4);
    CHECK(fs::path("a/./b/../c").lexically_normal() == "a/c");

    std::vector<std::pair<std::string, int>> seen;
    fs::recursive_directory_iterator it(base);
    for (; it != fs::recursive_directory_iterator(); ++it) seen.emplace_back(it->path().filename().string(), it.depth());
    std::sort(seen.begin(), seen.end());
    const std::vector<std::pair<std::string, int>> want = {{"deep.txt", 2}, {"empty", 0}, {"hard", 0}, {"one", 0},
                                                           {"save.dat", 1}, {"soft", 0}, {"soft2", 0}, {"two", 1}};
    CHECK(seen == want);
    int shallow = 0;
    for (fs::recursive_directory_iterator i(base), end; i != end; ++i, ++shallow) i.disable_recursion_pending();
    CHECK(shallow == 5);
    fs::recursive_directory_iterator none(base / "nothing", ec);
    CHECK(ec == std::errc::no_such_file_or_directory && none == fs::recursive_directory_iterator());

    fs::copy(base / "one", base / "copy", fs::copy_options::recursive);
    CHECK(fs::exists(base / "copy" / "two" / "deep.txt"));
    const fs::path before = fs::current_path();
    fs::current_path(base);
    CHECK(fs::exists("hard"));
    fs::current_path(before);
    CHECK(fs::remove(base / "hard") && fs::remove(base / "empty") && fs::remove_all(base) == 11 && !fs::exists(base));
}

// ~shared_future<void>() is a function of the dylib. The state here is one of the game's own: owners - 1 after the table of
// methods, whose third is __on_zero_shared.
int g_ended = 0;
struct SharedState {
    void* const* methods;
    long owners;
};
void test_shared_future() {
    static void* const methods[4] = {nullptr, nullptr, reinterpret_cast<void*>(+[](SharedState*) { ++g_ended; }), nullptr};
    static_assert(sizeof(std::shared_future<void>) == sizeof(void*));
    SharedState state{methods, 1};  // two owners
    SharedState* futures[3] = {&state, &state, nullptr};
    auto* const typed = reinterpret_cast<std::shared_future<void>*>(opaque(futures));
    CHECK(typed[0].valid() && !typed[2].valid());
    typed[0].~shared_future();
    CHECK(g_ended == 0 && opaque(state).owners == 0);
    typed[1].~shared_future();
    CHECK(g_ended == 1);
    typed[2].~shared_future();  // one that was never given a state
    CHECK(g_ended == 1);
}

struct OwnBadCast : std::bad_cast {};
void test_bad_cast() {
    std::string said;
    try {
        throw OwnBadCast();
    } catch (const std::exception& e) {
        said = e.what();
    }
    CHECK(said == "std::bad_cast");
}

}  // namespace

extern "C" int guest_main(const char* dir) {
    struct {
        const char* name;
        void (*fn)();
    } const tests[] = {{"wstring", &test_wstring},           {"regex", &test_regex},
                       {"insert", &test_insert},
                       {"char streams", &test_narrow_streams}, {"wide streams", &test_wide_streams},
                       {"own buffer", &test_custom_buffer},  {"locale", &test_locale},
                       {"errors", &test_errors},             {"shared future", &test_shared_future},
                       {"bad cast", &test_bad_cast}};
    for (const auto& t : tests) {
        const int before = g_failed;
        try {
            t.fn();
        } catch (const std::exception& e) {
            ++g_failed;
            printf("  exception: %s\n", e.what());
        }
        printf("%s: %s\n", t.name, g_failed == before ? "ok" : "FAILED");
    }
    try {
        test_files(dir);
    } catch (const std::exception& e) {
        ++g_failed;
        printf("  exception: %s\n", e.what());
    }
    printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
