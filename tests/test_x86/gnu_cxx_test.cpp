// What programs of 2007 - 2013 do with GNU's C++ library (runtime/x86/gnu_cxx), against the copy we ship for them.
// Made into a Mac library by tools/build_gnu_cxx.py --test, loaded and called by programs/gnu_cxx.c.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <list>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <vector>

using namespace std;

extern "C" { __attribute__((visibility("hidden"))) void* __dso_handle = &__dso_handle; }  // the linker's on a Mac
// The headers here are of a newer library: what they name that a program of that time does not.
namespace std {
void __throw_out_of_range_fmt(const char* text, ...) { __throw_out_of_range(text); }
struct _List_node_base {  // as a list's nodes were called
    void hook(_List_node_base*) throw();
    void unhook() throw();
    void reverse() throw();
    void transfer(_List_node_base*, _List_node_base*) throw();
    static void swap(_List_node_base&, _List_node_base&) throw();
};
namespace __detail {
#define OLD(p) reinterpret_cast<std::_List_node_base*>(p)
void _List_node_base::_M_hook(_List_node_base* p) throw() { OLD(this)->hook(OLD(p)); }
void _List_node_base::_M_unhook() throw() { OLD(this)->unhook(); }
void _List_node_base::_M_reverse() throw() { OLD(this)->reverse(); }
void _List_node_base::_M_transfer(_List_node_base* a, _List_node_base* b) throw() { OLD(this)->transfer(OLD(a), OLD(b)); }
void _List_node_base::swap(_List_node_base& a, _List_node_base& b) throw() { std::_List_node_base::swap(*OLD(&a), *OLD(&b)); }
}
}
static int number(const string& s) { int n = 0; for (size_t i = 0; i < s.size(); i++) n = n * 10 + s[i] - '0'; return n; }

static int bad;
static void check(bool ok, const char* what) {
    printf("%s   %s\n", ok ? "ok" : "FAIL", what);
    bad += !ok;
}

struct Base { virtual ~Base() {} };
struct Left : Base { int n; };
struct Right : Base { string s; };
struct Mine : runtime_error { int code; Mine(const string& s, int c) : runtime_error(s), code(c) {} ~Mine() throw() {} };

static string g_early = string("made ") + "early";

static void strings() {
    check(g_early == "made early", "a string of the program's, made before it starts");
    string none, a("one"), b = a, c = a + " two";
    b += "!";
    check(a == "one" && b == "one!" && c == "one two" && none.empty() && !none.c_str()[0], "strings, shared until written");
    c.replace(0, 3, "three"); c.insert(5, ","); c.erase(c.find("two"));
    check(c == "three, " && c.find_last_of('e') == 4 && c.find("x") == string::npos && c.substr(1, 3) == "hre", "find, replace, insert, erase");
    for (int i = 0; i < 1000; i++) none += char('a' + i % 26);
    check(none.size() == 1000 && none[999] == char('a' + 999 % 26) && none.compare(0, 3, "abc") == 0, "a string that grows");
    vector<string> many(200, a);
    many.resize(50); many.clear();
    check(a == "one", "many users of one text");
    wstring w(L"wide"); w += L" text";
    check(w.size() == 9 && w.find(L't') == 5, "wide strings");
}

static void containers() {
    map<string, int> m;
    for (int i = 0; i < 500; i++) { char t[16]; sprintf(t, "%03d", (i * 37) % 500); m[t] = i; }
    int n = 0; bool sorted = true; string last;
    for (map<string, int>::iterator i = m.begin(); i != m.end(); ++i, ++n) { sorted = sorted && last < i->first; last = i->first; }
    for (int i = 0; i < 500; i += 2) { char t[16]; sprintf(t, "%03d", i); m.erase(t); }
    check(n == 500 && sorted && m.size() == 250 && m.count("001") && !m.count("002"), "a map: insert, walk, erase");
    list<int> l;
    for (int i = 0; i < 100; i++) l.push_back((i * 61) % 100);
    l.sort(); l.reverse();
    list<int> k(l.begin(), l.end()); l.splice(l.end(), k);
    check(l.size() == 200 && l.front() == 99 && l.back() == 0 && k.empty(), "a list: sort, reverse, splice");
    vector<double> v(1000);
    for (int i = 0; i < 1000; i++) v[i] = (i * 7919) % 1000 / 8.0;
    sort(v.begin(), v.end());
    check(v[0] == 0 && v[999] == 999 / 8.0 && binary_search(v.begin(), v.end(), 5.5), "a vector, sorted");
    set<string> s; deque<int> d;
    s.insert("b"); s.insert("a"); s.insert("b");
    for (int i = 0; i < 3000; i++) { d.push_front(i); d.push_back(-i); }
    check(s.size() == 2 && *s.begin() == "a" && d.size() == 6000 && d[2999] == 0 && d[0] == 2999, "a set and a deque");
}

static void streams() {
    ostringstream o;
    o << "n=" << 42 << ' ' << setprecision(4) << 3.14159 << ' ' << hex << 255 << ' ' << boolalpha << true << ' ' << setw(6) << setfill('*') << dec << -7;
    check(o.str() == "n=42 3.142 ff true ****-7", "writing into a string");
    istringstream i("17 2.5e3 word 0x1f -9");
    int a = 0, h = 0, neg = 0; double x = 0; string w;
    i >> a >> x >> w >> hex >> h >> dec >> neg;
    check(a == 17 && x == 2500 && w == "word" && h == 31 && neg == -9 && !i.fail(), "reading from a string");
    i >> a;
    check(i.fail() && i.eof(), "the end of the text");
    stringstream both; both << 1 << ' ' << 2; int p = 0, q = 0; both >> p >> q;
    check(p == 1 && q == 2, "a stream both ways");
    wostringstream wo; wo << L"w" << 1.5;
    check(wo.str() == L"w1.5", "a wide stream");
    cout << "ok   cout, " << 1 << " number" << endl;
    cerr << "";
    check(isalpha('q', locale::classic()) && toupper('q', locale::classic()) == 'Q' && locale().name() == "C", "the locale");
}

static void files(const char* name) {
    {
        ofstream f(name, ios::binary);
        check(f.is_open(), "a file to write");
        for (int i = 0; i < 20000; i++) f << i << '\n';
        check(f.good() && f.tellp() == streampos(108890), "where writing is");
    }
    ifstream f(name, ios::binary);
    string line; int n = 0; long sum = 0;
    while (getline(f, line)) { sum += number(line); n++; }
    check(n == 20000 && sum == 199990000, "the lines come back");
    f.clear(); f.seekg(0, ios::end);
    const streampos end = f.tellg();
    f.seekg(-6, ios::end); getline(f, line);
    check(end == streampos(108890) && line == "19999", "from the end");
    f.seekg(108890 / 2); char b[8] = {0}; f.read(b, 7);
    check(f.gcount() == 7 && f.tellg() == streampos(108890 / 2 + 7), "from the middle");
    f.seekg(0);
    const string all((istreambuf_iterator<char>(f)), istreambuf_iterator<char>());
    check(all.size() == 108890, "all of it");
    f.close();
    fstream e(name, ios::in | ios::out | ios::binary);
    e.seekp(10); e.write("ABC", 3); e.seekg(9); char t[6] = {0}; e.read(t, 5);
    check(!memcmp(t + 1, "ABC", 3), "written in the middle and read back");
    ifstream none("/no/such/file");
    check(!none && !none.is_open(), "a file that is not there");
    remove(name);
}

template <class E, class F> static bool throws(F f, const char* text = 0) {
    try { f(); }
    catch (E& e) { return !text || strstr(e.what(), text); }
    catch (...) { printf("     something else was thrown\n"); }
    return false;
}
static void of_vector() { vector<int> v(3); v.at(7) = 1; }
static void of_string() { string("abc").substr(9); }
static void of_stream() { ifstream f; f.exceptions(ios::failbit | ios::badbit); f.open("/no/such/file"); }
static void of_cast() { Left l; Base& b = l; dynamic_cast<Right&>(b).s = "x"; }
static void of_long() { string s; s.resize(s.max_size() + 1); }
static void own() { throw Mine("mine", 5); }
static void exceptions() {
    check(throws<out_of_range>(of_vector), "vector::at");
    check(throws<out_of_range>(of_string, "pos") && throws<exception>(of_string), "string::substr, by its base too");
    check(throws<ios_base::failure>(of_stream) && throws<exception>(of_stream), "a stream that throws");
    check(throws<bad_cast>(of_cast), "a cast to another class");
    check(throws<length_error>(of_long), "too long a string");
    check(throws<runtime_error>(own, "mine"), "one of the program's own");
    bool through = false;
    try {
        ostringstream o; o.exceptions(ios::badbit);
        try { o << 1; throw Mine("inner", 6); } catch (Mine& m) { through = m.code == 6; throw; }
    } catch (exception& e) { through = through && typeid(e) == typeid(Mine) && !strcmp(e.what(), "inner"); }
    check(through, "thrown again");
    Left l; Base& b = l;
    check(dynamic_cast<Left*>(&b) == &l && !dynamic_cast<Right*>(&b) && typeid(b).name() == string("4Left"), "type information");
}

extern "C" int gnu_cxx_test(const char* file) {
    strings();
    containers();
    streams();
    files(file);
    exceptions();
    return bad;
}
