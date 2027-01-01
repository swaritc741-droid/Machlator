// The streams of GNU's C++ library with the sizes macOS had: its mbstate_t is 128 bytes and its mutex 64, so a file
// position goes back to the caller through memory and a file stream is larger than on Linux. Made out of the templates
// in the installed library's headers; the rest of the library does not care about either (build_gnu_cxx.py).
#include "sizes.h"

#include <bits/cxxabi_forced.h>
#include <ext/stdio_sync_filebuf.h>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <iostream>
#include <istream>
#include <sstream>
#include <sys/uio.h>
#include <unistd.h>

extern "C" long long mac_file_size(int fd);  // gnu_side.c

namespace std {
__basic_file<char>::__basic_file(__c_lock*) throw() : _M_cfile(0), _M_cfile_created(false) {}
__basic_file<char>::~__basic_file() { close(); }

__basic_file<char>* __basic_file<char>::open(const char* name, ios_base::openmode mode, int) {
    if (is_open()) return 0;
    const bool in = mode & ios_base::in, out = mode & ios_base::out, app = mode & ios_base::app;
    const bool cut = mode & ios_base::trunc, bin = mode & ios_base::binary;
    const char* how = 0;
    if (app) how = cut ? 0 : in ? (bin ? "a+b" : "a+") : (bin ? "ab" : "a");
    else if (in && out) how = cut ? (bin ? "w+b" : "w+") : (bin ? "r+b" : "r+");
    else if (in) how = cut ? 0 : bin ? "rb" : "r";
    else if (out) how = bin ? "wb" : "w";
    if (!how || !(_M_cfile = fopen(name, how))) return 0;
    _M_cfile_created = true;
    return this;
}
__basic_file<char>* __basic_file<char>::sys_open(__c_file* file, ios_base::openmode) {
    if (is_open() || !file) return 0;
    fflush(file);
    _M_cfile = file;
    _M_cfile_created = false;
    return this;
}
__basic_file<char>* __basic_file<char>::sys_open(int fd, ios_base::openmode mode) throw() {
    if (is_open()) return 0;
    const bool in = mode & ios_base::in, out = mode & ios_base::out;
    if (!(_M_cfile = fdopen(fd, in && out ? "r+" : out ? (mode & ios_base::app ? "a" : "w") : "r"))) return 0;
    _M_cfile_created = true;
    if (fd == 0) setvbuf(_M_cfile, 0, _IONBF, 0);
    return this;
}
__basic_file<char>* __basic_file<char>::close() {
    if (!is_open()) return 0;
    const int bad = _M_cfile_created ? fclose(_M_cfile) : 0;
    _M_cfile = 0;
    return bad ? 0 : this;
}
bool __basic_file<char>::is_open() const throw() { return _M_cfile != 0; }
int __basic_file<char>::fd() throw() { return fileno(_M_cfile); }
__c_file* __basic_file<char>::file() throw() { return _M_cfile; }

static streamsize put(int fd, const char* s, streamsize n) {
    streamsize left = n;
    while (left > 0) {
        const ssize_t done = write(fd, s, left);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) break;
        left -= done;
        s += done;
    }
    return n - left;
}
streamsize __basic_file<char>::xsputn(const char* s, streamsize n) { return put(fd(), s, n); }
streamsize __basic_file<char>::xsputn_2(const char* a, streamsize na, const char* b, streamsize nb) {
    const streamsize first = put(fd(), a, na);
    return first < na ? first : na + put(fd(), b, nb);
}
streamsize __basic_file<char>::xsgetn(char* s, streamsize n) {
    ssize_t got;
    do got = read(fd(), s, n);
    while (got < 0 && errno == EINTR);
    return got;
}
streamoff __basic_file<char>::seekoff(streamoff off, ios_base::seekdir way) throw() {
    return way == ios_base::beg || way == ios_base::cur || way == ios_base::end ? lseek(fd(), off, way) : -1;
}
int __basic_file<char>::sync() { return fflush(_M_cfile); }
streamsize __basic_file<char>::showmanyc() {
    const long long size = mac_file_size(fd());  // -1: not a file
    if (size < 0) return 0;
    const long long at = lseek(fd(), 0, SEEK_CUR);
    return at >= 0 && size > at ? size - at : 0;
}

// A stream's exception. The installed library throws one that is of the old and of the new class at once, by means of its
// own type information; programs of that time know the old class only.
void __throw_ios_failure(const char* what) { throw ios_base::failure(string(what)); }
void __throw_ios_failure(const char* what, int) { throw ios_base::failure(string(what)); }

#define MADE_FOR(C)                          \
    template class basic_streambuf<C>;       \
    template class basic_ios<C>;             \
    template class basic_istream<C>;         \
    template class basic_ostream<C>;         \
    template class basic_iostream<C>;        \
    template class basic_stringbuf<C>;       \
    template class basic_istringstream<C>;   \
    template class basic_ostringstream<C>;   \
    template class basic_stringstream<C>;    \
    template class basic_filebuf<C>;         \
    template class basic_ifstream<C>;        \
    template class basic_ofstream<C>;        \
    template class basic_fstream<C>;
MADE_FOR(char)
MADE_FOR(wchar_t)
}  // namespace std
// What Linux throws through a thread that is cancelled: nobody does here, but the streams' handlers name its type.
__cxxabiv1::__forced_unwind::~__forced_unwind() throw() {}
void __cxxabiv1::__forced_unwind::__pure_dummy() {}
template class __gnu_cxx::stdio_sync_filebuf<char>;
template class __gnu_cxx::stdio_sync_filebuf<wchar_t>;

// Code built with other headers of that time counts the uses of the shared empty string too, and would give it back at
// the last one: it starts with more than anybody can take away.
extern int empty_string[] __asm__("_ZNSs4_Rep20_S_empty_rep_storageE");
extern int empty_wstring[] __asm__("_ZNSbIwSt11char_traitsIwESaIwEE4_Rep20_S_empty_rep_storageE");
__attribute__((constructor(101))) static void keep_the_empty_strings() {
    empty_string[4] = empty_wstring[4] = 0x3FFFFFFF;
}
