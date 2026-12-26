// metal_runtime_msl_known.hpp: what the runtime knows of a game's shader sources from earlier runs, in memory and in its file.

#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "graphics/metal/metal_runtime_msl_known.hpp"

using namespace machlator::gfx::metal;
using namespace machlator::gfx::metal::msl;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    std::printf("%s: %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) ++g_failed;
}

ContentKey key(uint64_t n) { return {n, n * 3, n + 100}; }
std::string answer(uint64_t n) { return std::string(n % 7 * 13, static_cast<char>('a' + n % 26)) + std::to_string(n); }
bool has(const KnownAnswers& x, uint64_t n) {
    std::string got;
    return x.find(0, key(n), got) && got == answer(n);
}
off_t size_of(const std::string& path) {
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 ? st.st_size : -1;
}
void write_at(const std::string& path, const char* mode, long at, const std::string& bytes) {
    FILE* f = std::fopen(path.c_str(), mode);
    std::fseek(f, at, at < 0 ? SEEK_END : SEEK_SET);
    std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
}

void test_file(const std::string& path) {
    ::unlink(path.c_str());
    std::string got;
    {
        KnownAnswers x;
        check(!x.find(0, key(1), got) && x.add(0, key(1), "a") && x.size() == 0, "one that is not open knows nothing");
        check(x.open(path, 7) && x.size() == 0, "a new file is made");
        for (uint64_t n = 1; n <= 50; ++n) x.add(0, key(n), answer(n));
        check(x.size() == 50 && has(x, 1) && has(x, 7) && has(x, 50) && !has(x, 51), "what was added is known at once");
        ContentKey other = key(9);
        ++other.size;
        check(!x.find(1, key(9), got) && !x.find(0, other, got), "only for the same question about the same content");
        check(x.add(0, key(9), "other") && has(x, 9), "an answer that is there stays as it is");
        check(x.add(0, key(60), std::string(2u << 20, 'x')) && !x.find(0, key(60), got), "a huge answer is not kept");
    }
    const off_t whole = size_of(path);
    {
        KnownAnswers x;
        check(x.open(path, 7) && x.size() == 50 && has(x, 1) && has(x, 7) && has(x, 50) && size_of(path) == whole, "the next run knows them all");
    }
    // Killed in the middle of a record, at every byte of it.
    bool cut_ok = true;
    for (int cut = 1; cut < 60; cut += 7) {
        {
            KnownAnswers x;
            x.open(path, 7);
            x.add(0, key(51), std::string(30, 'z'));
        }
        cut_ok = cut_ok && ::truncate(path.c_str(), whole + cut) == 0;
        KnownAnswers x;
        cut_ok = cut_ok && x.open(path, 7) && x.size() == 50 && size_of(path) == whole;
    }
    check(cut_ok, "a record that was cut off is dropped");
    write_at(path, "ab", 0, std::string(77, '\xFF'));
    {
        KnownAnswers x;
        check(x.open(path, 7) && x.size() == 50 && size_of(path) == whole, "so is what makes no sense");
        check(x.add(0, key(51), answer(51)) && has(x, 51), "and the next one takes its place");
    }
    {
        KnownAnswers x;
        check(x.open(path, 7) && x.size() == 51 && has(x, 51), "where the next run finds it");
    }
    write_at(path, "r+b", static_cast<long>(whole / 2), "\xEE");
    {
        KnownAnswers x;
        check(x.open(path, 7) && x.size() > 5 && x.size() < 45 && has(x, 1) && !has(x, 51), "nothing is taken from a damaged record on");
    }
    write_at(path, "r+b", 8, "\x7f");  // the version
    {
        KnownAnswers x;
        check(x.open(path, 7) && x.size() == 0 && size_of(path) == 24, "a file of another version is started anew");
    }
    {
        KnownAnswers x;
        check(x.open(path, 7) && x.add(0, key(3), answer(3)) && x.open(path, 7) && x.size() == 1, "one for another compiler to find");
        check(x.open(path, 8) && x.size() == 0 && size_of(path) == 24 && !has(x, 3), "which takes nothing of it");
        check(x.open(path, 7) && x.size() == 0, "nor does the first one, afterwards");
    }
    write_at(path, "wb", 0, "short");
    {
        KnownAnswers x;
        check(x.open(path, 7) && x.size() == 0 && x.add(0, key(9), answer(9)) && has(x, 9), "so is a foreign one");
        check(x.open(path, 7) && x.size() == 1, "opening it again reads it again");
    }
    check(!KnownAnswers().open("/nonexistent/dir/x.idx", 7), "a path that cannot be made");
    {
        ::unlink(path.c_str());
        KnownAnswers x;
        x.open(path, 7);
        std::vector<std::thread> t;
        for (uint64_t i = 0; i < 6; ++i) {
            t.emplace_back([&x, i] {
                std::string a;
                for (uint64_t k = 0; k < 300; ++k) {
                    const uint64_t n = 1000 + (k * 7 + i * 50) % 900;
                    if (!x.find(0, key(n), a)) x.add(0, key(n), answer(n));
                }
            });
        }
        for (auto& th : t) th.join();
        KnownAnswers y;
        bool all = y.open(path, 7) && y.size() == x.size() && x.size() >= 300;
        for (uint64_t n = 1000; n < 1900; ++n) all = all && has(x, n) == has(y, n);
        check(all, "six threads at once: each answer is written once");
    }
    ::unlink(path.c_str());
}

void test_answers() {
    std::vector<KnownFunction> in(3), out;
    in[0].entry = {"main0", ShaderStage::Vertex};
    in[0].stage_in_attrs = {{3, 6, 1}, {31, 53, 0}, {255, 0, 1}};
    in[1].entry = {"main0_wl", ShaderStage::Compute};
    in[2].entry = {"", ShaderStage::Fragment};
    const std::string f = encode_functions(in);
    bool same = decode_functions(f, out) && out.size() == 3;
    for (size_t i = 0; same && i < 3; ++i) {
        same = out[i].entry.name == in[i].entry.name && out[i].entry.stage == in[i].entry.stage &&
               out[i].stage_in_attrs.size() == in[i].stage_in_attrs.size();
        for (size_t k = 0; same && k < in[i].stage_in_attrs.size(); ++k) {
            const StageInAttr &a = in[i].stage_in_attrs[k], &b = out[i].stage_in_attrs[k];
            same = a.location == b.location && a.data_type == b.data_type && a.role == b.role;
        }
    }
    check(same, "a library's functions come back as they were");

    air::AirParamMeta p, q;
    p.arg_idx = 4;
    p.semantic = "air.indirect_buffer";
    p.unknown = "u";
    p.location_idx = 7;
    p.location_count = 2;
    p.unused = true;
    p.interp_centroid = true;
    p.arg_name = "set0";
    p.type_name = "Set0";
    p.user_name = "n";
    p.arg_members = {{0, 8, 0, 1, "air.buffer", "a"}, {8, 8, 5, 16, "air.texture", "t"}, {136, 4, UINT32_MAX, 1, "", "x"}};
    p.arg_size = 144;
    p.arg_align = 8;
    p.access = "air.read";
    p.struct_members.resize(2);
    p.struct_members[0].type = "Inner";
    p.struct_members[0].members.resize(1);
    p.struct_members[0].members[0].name = "deep";
    p.struct_members[0].members[0].offset = 12;
    p.struct_members[1].id = 5;
    p.struct_members[1].count = 16;
    p.struct_members[1].kind = "air.texture";
    const std::string e = encode_param(p);
    // The bytes hold every field: what they give is written as the same bytes.
    check(decode_param(e, q) && encode_param(q) == e && q.arg_idx == 4 && q.semantic == p.semantic && q.unknown == "u" &&
              q.location_idx == 7 && q.location_count == 2 && q.unused && !q.interp_flat && !q.interp_no_perspective && q.interp_centroid &&
              !q.interp_sample && q.arg_name == "set0" && q.type_name == "Set0" && q.user_name == "n" && q.arg_members.size() == 3 &&
              q.arg_members[1].offset == 8 && q.arg_members[1].size == 8 && q.arg_members[1].id == 5 && q.arg_members[1].count == 16 &&
              q.arg_members[1].kind == "air.texture" && q.arg_members[1].name == "t" && q.arg_members[2].id == UINT32_MAX &&
              q.arg_size == 144 && q.arg_align == 8 && q.access == "air.read" && q.struct_members.size() == 2 &&
              q.struct_members[0].type == "Inner" && q.struct_members[0].members[0].name == "deep" &&
              q.struct_members[0].members[0].offset == 12 && q.struct_members[1].id == 5 && q.struct_members[1].count == 16 &&
              q.struct_members[1].kind == "air.texture",
          "so does an argument buffer");
    bool refused = true;
    for (size_t n = 0; n < e.size(); ++n) refused = refused && !decode_param(e.substr(0, n), q);
    for (size_t n = 0; n < f.size(); ++n) refused = refused && !decode_functions(f.substr(0, n), out);
    for (size_t n = 0; n + 4 <= e.size(); ++n) {  // any count or length made huge: no crash, no endless list
        std::string bad = e;
        bad.replace(n, 4, "\xFF\xFF\xFF\x7F");
        decode_param(bad, q);
    }
    check(refused && !decode_param(e + "x", q) && !decode_functions(f + "x", out), "an answer that is too short or too long is none");
}

void test_keys() {
    MslOptions none, a, b;
    a.defines = {{"N", "1"}};
    b.defines = {{"N", "2"}};
    const std::string s(1000, 'x');
    std::vector<ContentKey> keys = {source_key(s, none), source_key(s, a), source_key(s, b), source_key(s + " ", none), source_key("", none)};
    for (size_t i = 0; i < s.size(); i += 37) {
        std::string t = s;
        t[i] = 'y';
        keys.push_back(source_key(t, none));
    }
    bool apart = true;
    for (size_t i = 0; i < keys.size(); ++i) {
        for (size_t k = 0; k < i; ++k) apart = apart && keys[i].a != keys[k].a && keys[i].b != keys[k].b;
    }
    check(apart && source_key(s, a) == source_key(std::string(1000, 'x'), a), "sources and defines are told apart");
}
}  // namespace

int main() {
    test_file("/tmp/mlr_msl_known_test_" + std::to_string(::getpid()) + ".idx");
    test_answers();
    test_keys();
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
