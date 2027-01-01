#include "steam_cloud.hpp"

// MLR_STEAM_CLOUD_TEST: tests/test_steam_cloud, against a stand-in Steam client.
#if !defined(__ANDROID__) && !defined(MLR_STEAM_CLOUD_TEST)

namespace machlator::frameworks {
void steam_cloud_before_start(const std::string&) {}
void steam_cloud_after_game() {}
bool steam_cloud_uploading_after_game() { return false; }
void steam_cloud_stop_upload() {}
void set_cloud_choice_sink(CloudChoiceSink) {}
void set_cloud_upload_sink(CloudUploadSink) {}
void set_cloud_host_refresh_sink(CloudHostRefreshSink) {}
}  // namespace machlator::frameworks

#else

#include <fcntl.h>
#include <fnmatch.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "../core/logger.hpp"
#include "frameworks_core.hpp"
#include "host_net.hpp"
#include "steam_bridge.hpp"

namespace machlator::frameworks {
namespace {

namespace fs = std::filesystem;

constexpr const char* kTag = "MLR_CLOUD";
constexpr uint64_t kMaxFile = 1ull << 30;
constexpr int kStallSeconds = 60;  // a transfer with no byte moving for this long fails (Steam's HTTP client)
constexpr int kHostConnectSeconds = 15;  // a cloud endpoint that does not answer its connection is given up on sooner
constexpr uint64_t kLarge = 32ull << 20;  // larger files go one at a time, through Steam's HTTP client
constexpr uint32_t kAllPlatforms = 0xffffffffu, kMacOS = 2;

using Clock = std::chrono::steady_clock;

bool same(const std::string& a, const char* b) { return strcasecmp(a.c_str(), b) == 0; }

// --- SHA-1: the cloud names a file's contents by it ------------------------------------------------------------------

class Sha1 {
public:
    void add(const uint8_t* p, size_t n) {
        bytes_ += n;
        while (n) {
            const size_t k = std::min(n, sizeof(buf_) - used_);
            std::memcpy(buf_ + used_, p, k);
            used_ += k;
            p += k;
            n -= k;
            if (used_ == sizeof(buf_)) block();
        }
    }
    std::string hex() {
        const uint64_t bits = bytes_ * 8;
        const uint8_t one = 0x80, zero = 0;
        add(&one, 1);
        while (used_ != 56) add(&zero, 1);
        for (int i = 7; i >= 0; --i) {
            const auto b = static_cast<uint8_t>(bits >> (i * 8));
            add(&b, 1);
        }
        static const char* digits = "0123456789abcdef";
        std::string s;
        for (int i = 0; i < 20; ++i) {
            const auto b = static_cast<uint8_t>(h_[i / 4] >> (24 - (i % 4) * 8));
            s += digits[b >> 4];
            s += digits[b & 15];
        }
        return s;
    }

private:
    static uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }
    void block() {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = static_cast<uint32_t>(buf_[i * 4]) << 24 | static_cast<uint32_t>(buf_[i * 4 + 1]) << 16 |
                   static_cast<uint32_t>(buf_[i * 4 + 2]) << 8 | buf_[i * 4 + 3];
        }
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5a827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ed9eba1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8f1bbcdc;
            } else {
                f = b ^ c ^ d;
                k = 0xca62c1d6;
            }
            const uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = rol(b, 30);
            b = a;
            a = t;
        }
        h_[0] += a;
        h_[1] += b;
        h_[2] += c;
        h_[3] += d;
        h_[4] += e;
        used_ = 0;
    }
    uint32_t h_[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    uint8_t buf_[64] = {};
    size_t used_ = 0;
    uint64_t bytes_ = 0;
};

std::string sha1_hex(const std::string& data) {
    Sha1 s;
    s.add(reinterpret_cast<const uint8_t*>(data.data()), data.size());
    return s.hex();
}

bool read_whole(const fs::path& p, std::string& out) {
    std::error_code ec;
    const uint64_t size = fs::file_size(p, ec);
    if (ec || size > kMaxFile) return false;
    std::ifstream f(p, std::ios::binary);
    out.resize(size);
    return static_cast<bool>(f.read(out.data(), static_cast<std::streamsize>(size)));
}

bool sha1_file(const fs::path& p, std::string& hex) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    Sha1 s;
    std::vector<char> buf(1 << 18);
    while (f.read(buf.data(), static_cast<std::streamsize>(buf.size())) || f.gcount() > 0) {
        s.add(reinterpret_cast<const uint8_t*>(buf.data()), static_cast<size_t>(f.gcount()));
    }
    if (f.bad()) return false;
    hex = s.hex();
    return true;
}

bool write_whole(const fs::path& p, const std::string& data) {
    const int fd = ::open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    size_t at = 0;
    while (at < data.size()) {
        const ssize_t n = ::write(fd, data.data() + at, data.size() - at);
        if (n <= 0) {
            ::close(fd);
            return false;
        }
        at += static_cast<size_t>(n);
    }
    const bool ok = ::fsync(fd) == 0;
    return ::close(fd) == 0 && ok;
}

// --- the game's Steam Cloud rules, as the launcher wrote them (text KeyValues: quoted keys and values, \\ \" \n \t) ---

struct Kv {
    std::string name, text;
    std::vector<Kv> kids;
    const Kv* get(const char* k) const {
        for (const Kv& c : kids) {
            if (same(c.name, k)) return &c;
        }
        return nullptr;
    }
    std::string str(const char* k) const {
        const Kv* v = get(k);
        return v ? v->text : std::string();
    }
};

class VdfText {
public:
    explicit VdfText(const std::string& s) : s_(s) {}
    bool parse(Kv& root) { return section(root, 0); }

private:
    enum Kind { kString, kOpen, kClose, kEnd, kBad };
    Kind token(std::string& out) {
        for (;;) {
            while (i_ < s_.size() && std::strchr(" \t\r\n", s_[i_])) ++i_;
            if (i_ + 1 < s_.size() && s_[i_] == '/' && s_[i_ + 1] == '/') {
                while (i_ < s_.size() && s_[i_] != '\n') ++i_;
                continue;
            }
            break;
        }
        if (i_ >= s_.size()) return kEnd;
        const char c = s_[i_];
        if (c == '{' || c == '}') {
            ++i_;
            return c == '{' ? kOpen : kClose;
        }
        out.clear();
        if (c != '"') {
            while (i_ < s_.size() && !std::strchr(" \t\r\n{}\"", s_[i_])) out += s_[i_++];
            return kString;
        }
        for (++i_; i_ < s_.size(); ++i_) {
            char ch = s_[i_];
            if (ch == '"') {
                ++i_;
                return kString;
            }
            if (ch == '\\' && i_ + 1 < s_.size()) {
                const char e = s_[++i_];
                if (e == 'n') ch = '\n';
                else if (e == 't') ch = '\t';
                else if (e == '\\' || e == '"') ch = e;
                else out += '\\', ch = e;
            }
            out += ch;
        }
        return kBad;
    }
    // The keys of a section up to its '}' (depth > 0) or the end of the text (depth 0).
    bool section(Kv& into, int depth) {
        for (;;) {
            Kv kv;
            const Kind k = token(kv.name);
            if (k == kEnd) return depth == 0;
            if (k == kClose) return depth > 0;
            if (k != kString) return false;
            const Kind v = token(kv.text);
            if (v == kOpen) {
                kv.text.clear();
                if (depth >= 32 || !section(kv, depth + 1)) return false;
            } else if (v != kString) {
                return false;
            }
            into.kids.push_back(std::move(kv));
        }
    }
    const std::string& s_;
    size_t i_ = 0;
};

// A rule's folder: its files are named "%<root>%<from>/<file>" in the cloud and are at `mac` in the Mac home.
struct Mapping {
    std::string prefix, mac, pattern;
    bool recursive;
    uint32_t platforms;
};

bool safe_rel(const std::string& rel) {
    if (rel.empty() || rel[0] == '/') return false;
    for (const auto& part : fs::path(rel)) {
        if (part == ".." || part == ".") return false;
    }
    return true;
}

// Where a Mac root of a rootoverride is in the Mac home; nullptr for roots not in the home (gameinstall).
const char* mac_root(const std::string& root) {
    if (same(root, "MacHome")) return "";
    if (same(root, "MacAppSupport")) return "Library/Application Support";
    if (same(root, "MacDocuments")) return "Documents";
    return nullptr;
}

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
    for (size_t i = 0; !from.empty() && i + from.size() <= s.size();) {
        if (strncasecmp(s.c_str() + i, from.c_str(), from.size()) != 0) {
            ++i;
            continue;
        }
        s.replace(i, from.size(), to);
        i += to.size();
    }
    return s;
}

std::string slashes(std::string s) {
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

bool below_root(const std::string& s, std::string& out) {
    out.clear();
    for (const auto& part : fs::path(slashes(s))) {
        const std::string p = part.string();
        if (p.empty() || p == "/" || p == ".") continue;
        if (!out.empty()) out += '/';
        out += p;
    }
    return out.empty() || safe_rel(out);
}

bool exists_folded(const fs::path& home, const std::string& rel);

// A Unity game's saves without a rule for macOS (Saleblazers, 0.4.77: its developer gave the cloud only the Windows
// folder, so Steam's Mac client would not bring them down either): Unity keeps them on Windows in
// %LocalLow%/<company>/<product>/... and on macOS in Application Support/<bundle id>/... (or <company>/<product> in older
// Unity versions); the folder the game already has in the home decides, the bundle id's when it has neither.
bool unity_fallback(const std::string& root, const std::string& from, const fs::path& home, const std::string& bundle_id,
                    std::string& mac) {
    if (!same(root, "WinAppDataLocalLow")) return false;
    std::vector<std::string> parts;
    for (const auto& p : fs::path(from)) parts.push_back(p.string());
    if (parts.size() < 2) return false;
    std::string rest;
    for (size_t i = 2; i < parts.size(); ++i) rest += "/" + parts[i];
    const std::string by_company = "Library/Application Support/" + parts[0] + "/" + parts[1];
    const std::string by_id = bundle_id.empty() ? std::string() : "Library/Application Support/" + bundle_id;
    if (!by_id.empty() && exists_folded(home, by_id)) mac = by_id + rest;
    else if (exists_folded(home, by_company)) mac = by_company + rest;
    else if (!by_id.empty()) mac = by_id + rest;
    else return false;
    return true;
}

// The rules for macOS (savefiles with a MacOS rootoverride into the home), as Steam's Mac client reads them; the same
// reading as the Linux build's cloud_rules (linux/host/host_cloud.cpp). A Unity game's Windows saves without one go
// where its Mac build keeps them (unity_fallback).
std::vector<Mapping> mac_mappings(const Kv& ufs, uint32_t account, const fs::path& home, const std::string& bundle_id) {
    std::vector<Mapping> out;
    const Kv* files = ufs.get("savefiles");
    const Kv* overs = ufs.get("rootoverrides");
    // The rules as they came, for the log: what the game's developer gave the cloud.
    if (files) {
        for (const Kv& r : files->kids) {
            std::string platforms;
            if (const Kv* only = r.get("platforms")) {
                for (const Kv& k : only->kids) platforms += (platforms.empty() ? "" : ",") + k.text;
            }
            MLR_LOGI(kTag, "Steam Cloud: the game's rule %s: root %s, path '%s', pattern '%s'%s%s%s", r.name.c_str(),
                     r.str("root").c_str(), r.str("path").c_str(), r.str("pattern").c_str(),
                     r.str("recursive") == "1" ? ", with subfolders" : "", platforms.empty() ? "" : ", only ",
                     platforms.c_str());
        }
    }
    if (overs) {
        for (const Kv& o : overs->kids) {
            MLR_LOGI(kTag, "Steam Cloud: the game's root override %s: %s on %s (%s) -> %s, add '%s'%s", o.name.c_str(),
                     o.str("root").c_str(), o.str("os").c_str(), o.str("oscompare").c_str(),
                     o.str("useinstead").c_str(), o.str("addpath").c_str(),
                     o.get("pathtransforms") ? ", with path transforms" : "");
        }
    }
    if (!files) return out;
    static const Kv no_overrides;
    if (!overs) overs = &no_overrides;
    const std::string acc = std::to_string(account);
    const std::string steam64 = std::to_string(76561197960265728ull + account);
    auto tokens = [&](std::string s) {
        return replace_all(replace_all(std::move(s), "{64BitSteamID}", steam64), "{Steam3AccountID}", acc);
    };
    for (const Kv& rule : files->kids) {
        const std::string root = rule.str("root");
        if (root.empty() || root.find_first_of("/\\.%") != std::string::npos) continue;
        uint32_t platforms = kAllPlatforms;  // every system
        if (const Kv* only = rule.get("platforms"); only && !only->kids.empty()) {
            uint32_t mask = 0;
            for (const Kv& k : only->kids) {
                if (same(k.text, "all")) mask = kAllPlatforms;
                else if (same(k.text, "Windows")) mask |= 1;
                else if (same(k.text, "MacOS")) mask |= 2;
                else if (same(k.text, "Linux")) mask |= 4;
            }
            if (!(mask & kMacOS)) continue;
            platforms = mask ? mask : kAllPlatforms;
        }
        const Kv* over = nullptr;
        for (const Kv& o : overs->kids) {
            if (same(o.str("os"), "MacOS") && o.str("oscompare") != "!=" && same(o.str("root"), root.c_str())) over = &o;
        }
        // A rule for a Mac folder itself (root MacAppSupport and the like: the Mac build's own saves) goes there as is.
        if (const char* own = mac_root(root)) {
            std::string from;
            if (!below_root(tokens(rule.str("path")), from)) continue;
            std::string pattern = rule.str("pattern");
            if (pattern.empty() || pattern == "*.*") pattern = "*";
            const std::string mac = (fs::path(own) / from).lexically_normal().generic_string();
            out.push_back({"%" + root + "%" + (from.empty() ? "" : from + "/"), mac == "." ? std::string() : mac,
                           pattern, rule.str("recursive") == "1", platforms});
            MLR_LOGI(kTag, "Steam Cloud rule: %s%s -> ~/%s%s", out.back().prefix.c_str(), pattern.c_str(),
                     out.back().mac.c_str(), out.back().recursive ? " (with subfolders)" : "");
            continue;
        }
        const char* to_root = over ? mac_root(over->str("useinstead")) : nullptr;
        if (!to_root) {
            std::string from, mac;
            if (over || !below_root(tokens(rule.str("path")), from) ||
                !unity_fallback(root, from, home, bundle_id, mac)) {
                continue;
            }
            std::string pattern = rule.str("pattern");
            if (pattern.empty() || pattern == "*.*") pattern = "*";
            out.push_back({"%" + root + "%" + (from.empty() ? "" : from + "/"), mac, pattern, rule.str("recursive") == "1",
                           platforms});
            MLR_LOGI(kTag, "Steam Cloud rule: %s%s -> ~/%s%s (no rule for macOS: where the game's Unity keeps them there)",
                     out.back().prefix.c_str(), pattern.c_str(), mac.c_str(),
                     out.back().recursive ? " (with subfolders)" : "");
            continue;
        }
        std::string mac_path = slashes(rule.str("path"));
        bool unknown = false;
        if (const Kv* tr = over->get("pathtransforms")) {
            for (const Kv& t : tr->kids) {
                const std::string find = slashes(t.str("find")), replace = slashes(t.str("replace"));
                std::string below;
                if (!find.empty()) {
                    mac_path = replace_all(mac_path, find, replace);
                } else if (below_root(mac_path, below) && below.empty()) {
                    mac_path = replace;
                } else if (!replace.empty()) {
                    unknown = true;
                }
            }
        }
        std::string from, to, add;
        if (unknown || !below_root(tokens(rule.str("path")), from) || !below_root(tokens(mac_path), to) ||
            !below_root(tokens(over->str("addpath")), add)) {
            continue;
        }
        std::string pattern = rule.str("pattern");
        if (pattern.empty() || pattern == "*.*") pattern = "*";
        const std::string mac = (fs::path(to_root) / add / to).lexically_normal().generic_string();
        out.push_back({"%" + root + "%" + (from.empty() ? "" : from + "/"), mac == "." ? std::string() : mac, pattern,
                       rule.str("recursive") == "1", platforms});
        MLR_LOGI(kTag, "Steam Cloud rule: %s%s -> ~/%s%s", out.back().prefix.c_str(), pattern.c_str(),
                 out.back().mac.c_str(), out.back().recursive ? " (with subfolders)" : "");
    }
    return out;
}

bool matches(const Mapping& m, const std::string& tail) {
    if (!m.recursive && tail.find('/') != std::string::npos) return false;
    const std::string name = tail.substr(tail.rfind('/') + 1);
    return fnmatch(m.pattern.c_str(), name.c_str(), FNM_CASEFOLD | FNM_NOESCAPE) == 0;
}

fs::path resolve(const fs::path& home, const std::string& rel);

bool exists_folded(const fs::path& home, const std::string& rel) {
    std::error_code ec;
    return fs::is_directory(resolve(home, rel), ec);
}

// The path of `rel` in `home`, each part spelled as a file or folder already there spells it, case aside.
fs::path resolve(const fs::path& home, const std::string& rel) {
    fs::path at = home;
    for (const auto& part : fs::path(rel)) {
        const std::string want = part.string();
        if (want.empty()) continue;
        std::error_code ec;
        if (fs::exists(at / want, ec)) {
            at /= want;
            continue;
        }
        std::string found = want;
        for (auto it = fs::directory_iterator(at, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (same(it->path().filename().string(), want.c_str())) {
                found = it->path().filename().string();
                break;
            }
        }
        at /= found;
    }
    return at;
}

// --- protocol buffers, as far as the Cloud service's messages need them ----------------------------------------------

void pb_varint(std::string& b, uint64_t v) {
    do {
        b += static_cast<char>((v & 0x7f) | (v > 0x7f ? 0x80 : 0));
        v >>= 7;
    } while (v);
}
void pb_num(std::string& b, int field, uint64_t v) {
    pb_varint(b, static_cast<uint64_t>(field) << 3);
    pb_varint(b, v);
}
void pb_str(std::string& b, int field, const std::string& s) {
    pb_varint(b, (static_cast<uint64_t>(field) << 3) | 2);
    pb_varint(b, s.size());
    b += s;
}
struct Fields {
    std::map<int, std::vector<uint64_t>> nums;
    std::map<int, std::vector<std::string>> strs;
    uint64_t num(int f, uint64_t def = 0) const {
        const auto it = nums.find(f);
        return it == nums.end() || it->second.empty() ? def : it->second.front();
    }
    std::string str(int f) const {
        const auto it = strs.find(f);
        return it == strs.end() || it->second.empty() ? std::string() : it->second.front();
    }
    std::vector<std::string> all(int f) const {
        const auto it = strs.find(f);
        return it == strs.end() ? std::vector<std::string>() : it->second;
    }
    bool has(int f) const { return nums.count(f) || strs.count(f); }
};
bool pb_decode(const std::string& in, Fields& out) {
    size_t i = 0;
    auto varint = [&](uint64_t& v) {
        v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            if (i >= in.size()) return false;
            const auto c = static_cast<uint8_t>(in[i++]);
            v |= static_cast<uint64_t>(c & 0x7f) << shift;
            if (!(c & 0x80)) return true;
        }
        return false;
    };
    while (i < in.size()) {
        uint64_t key = 0, v = 0;
        if (!varint(key)) return false;
        const int field = static_cast<int>(key >> 3);
        switch (key & 7) {
        case 0:
            if (!varint(v)) return false;
            out.nums[field].push_back(v);
            break;
        case 1:
        case 5: {
            const size_t n = (key & 7) == 1 ? 8 : 4;
            if (in.size() - i < n) return false;
            std::memcpy(&v, in.data() + i, n);
            i += n;
            out.nums[field].push_back(v);
            break;
        }
        case 2:
            if (!varint(v) || in.size() - i < v) return false;
            out.strs[field].push_back(in.substr(i, static_cast<size_t>(v)));
            i += static_cast<size_t>(v);
            break;
        default:
            return false;
        }
    }
    return true;
}

uint32_t platform_mask(const std::vector<std::string>& names) {
    uint32_t mask = 0;
    for (const std::string& n : names) {
        if (same(n, "windows")) mask |= 1;
        else if (same(n, "macos")) mask |= 2;
        else if (same(n, "linux")) mask |= 4;
        else mask = kAllPlatforms;
    }
    return mask ? mask : kAllPlatforms;
}

// --- the signed-in Steam client, on a pipe of its own ----------------------------------------------------------------
// ISteamClient017: 0 CreateSteamPipe, 1 BReleaseSteamPipe, 2 ConnectToGlobalUser, 4 ReleaseUser, 5 GetISteamUser,
// 12 GetISteamGenericInterface. ISteamUser021: 1 BLoggedOn, 2 GetSteamID. ISteamRemoteStorage016: 20 GetQuota, 21
// IsCloudEnabledForAccount, 22 IsCloudEnabledForApp. ISteamUnifiedMessages001: 0 SendMethod, 1 GetMethodResponseInfo,
// 2 GetMethodResponseData, 3 ReleaseMethod. ISteamHTTP003: 0 CreateHTTPRequest, 2 SetHTTPRequestNetworkActivityTimeout,
// 3 SetHTTPRequestHeaderValue, 5 SendHTTPRequest, 11 GetHTTPResponseBodySize, 12 GetHTTPResponseBodyData,
// 14 ReleaseHTTPRequest, 16 SetHTTPRequestRawPostBody.

// The player waits for the upload no longer (steam_cloud_stop_upload): what is under way is given up; an open batch is
// still closed.
std::atomic<bool> g_stop{false};
std::atomic<bool> g_at_start{false}, g_at_end{false};  // an upload is going on: before the game, after it

constexpr int kGet = 1, kPut = 4;
using Headers = std::vector<std::pair<std::string, std::string>>;

Clock::time_point in(int64_t seconds) { return Clock::now() + std::chrono::seconds(seconds); }

class Client {
public:
    ~Client() {
        if (!client_) return;
        if (user_) fn<void, int32_t, int32_t>(client_, 4)(client_, pipe_, user_);
        if (pipe_) fn<bool, int32_t>(client_, 1)(client_, pipe_);
    }

    bool connect(int online_s) {
        if (!steam_bridge_client(c_)) {
            MLR_LOGW(kTag, "Steam Cloud: Valve's client is not loaded: saves not synced");
            return false;
        }
        int rc = 0;
        client_ = c_.create_interface("SteamClient017", &rc);
        steam_bridge_restore_signals("Steam Cloud");
        if (!client_) {
            MLR_LOGW(kTag, "Steam Cloud: no SteamClient017 from Valve's client: saves not synced");
            return false;
        }
        pipe_ = fn<int32_t>(client_, 0)(client_);
        user_ = pipe_ ? fn<int32_t, int32_t>(client_, 2)(client_, pipe_) : 0;
        void* su = user_ ? fn<void*, int32_t, int32_t, const char*>(client_, 5)(client_, user_, pipe_, "SteamUser021")
                         : nullptr;
        if (!su) {
            MLR_LOGW(kTag, "Steam Cloud: the client has no signed-in user (pipe %d, user %d): saves not synced", pipe_,
                     user_);
            return false;
        }
        const auto until = in(online_s);
        while (!fn<bool>(su, 1)(su)) {
            if (!wait(until, false)) {
                MLR_LOGW(kTag, "Steam Cloud: Steam is offline (waited up to %d s): saves not synced", online_s);
                return false;
            }
        }
        steam_id_ = fn<uint64_t>(su, 2)(su);
        rs_ = generic("STEAMREMOTESTORAGE_INTERFACE_VERSION016");
        um_ = generic("STEAMUNIFIEDMESSAGES_INTERFACE_VERSION001");
        http_ = generic("STEAMHTTP_INTERFACE_VERSION003");
        if (!rs_ || !um_ || !http_ || (steam_id_ >> 52) != 0x011) {
            MLR_LOGW(kTag, "Steam Cloud: the client lacks what a sync needs (storage %p, messages %p, HTTP %p, "
                     "account kind %llx): saves not synced", rs_, um_, http_,
                     static_cast<unsigned long long>(steam_id_ >> 52));
            return false;
        }
        if (!fn<bool>(rs_, 21)(rs_) || !fn<bool>(rs_, 22)(rs_)) {
            off_ = true;
            MLR_LOGI(kTag, "Steam Cloud is off for this account or game: saves not synced");
            return false;
        }
        return true;
    }
    bool off() const { return off_; }  // connect() failed because the player's or the game's Steam Cloud is off
    uint32_t account() const { return static_cast<uint32_t>(steam_id_); }
    uint64_t steam_id() const { return steam_id_; }

    // ISteamRemoteStorage as the game has it: 0 FileWrite, 13 FileExists, 18 GetFileCount.
    bool storage_put(const std::string& name, const std::string& body) {
        std::lock_guard<std::mutex> lock(pipe_mu_);
        return fn<bool, const char*, const void*, int32_t>(rs_, 0)(rs_, name.c_str(), body.data(), static_cast<int32_t>(body.size()));
    }
    bool storage_has(const std::string& name) {
        std::lock_guard<std::mutex> lock(pipe_mu_);
        return fn<bool, const char*>(rs_, 13)(rs_, name.c_str());
    }
    int32_t storage_count() {
        std::lock_guard<std::mutex> lock(pipe_mu_);
        return fn<int32_t>(rs_, 18)(rs_);
    }

    // What the game's cloud has free; false when unknown.
    bool available(uint64_t& free) {
        uint64_t total = 0;
        return fn<bool, uint64_t*, uint64_t*>(rs_, 20)(rs_, &total, &free) && total > 0 && free <= total;
    }

    // A Cloud service method: its EResult (1: OK, the answer in `out`; 0: no answer in time, or before the player's
    // stop unless `past_stop`).
    int call(const char* method, const std::string& body, Fields& out, Clock::time_point until, bool past_stop = false) {
        uint64_t h = 0;
        {
            std::lock_guard<std::mutex> lock(pipe_mu_);
            h = fn<uint64_t, const char*, const void*, uint32_t, uint64_t>(um_, 0)(
                um_, method, body.data(), static_cast<uint32_t>(body.size()), ++context_);
        }
        if (!h) return 0;
        int32_t result = 0;
        std::string data;
        const auto answered = [&] {
            std::lock_guard<std::mutex> lock(pipe_mu_);
            uint32_t size = 0;
            if (!fn<bool, uint64_t, uint32_t*, int32_t*>(um_, 1)(um_, h, &size, &result)) return false;
            data.assign(size, '\0');
            fn<bool, uint64_t, void*, uint32_t, bool>(um_, 2)(um_, h, data.data(), size, true);
            return true;
        };
        while (!answered()) {
            if (wait(until, past_stop)) continue;
            std::lock_guard<std::mutex> lock(pipe_mu_);
            fn<bool, uint64_t>(um_, 3)(um_, h);
            return 0;
        }
        if (result == 1 && !pb_decode(data, out)) return 0;
        return result;
    }

    // A request: true with the status and body once answered in time and before the player's stop. Up to kLarge
    // (`bytes`: what a download is expected to bring) it goes through Android's HTTP stack when there is one: no
    // detour through the host process, the phone's own name resolution and TLS, and several at once. What fails there
    // gets its turn with Steam's HTTP client, which gives up by itself after kStallSeconds without a byte moving.
    bool http(int method, const std::string& url, const Headers& headers, const std::string* body, int& status,
              std::string& out, Clock::time_point until, uint64_t bytes = 0) {
        if (url.rfind("https://", 0) == 0 && (body ? body->size() : bytes) <= kLarge && host_http_available()) {
            std::string why;
            if (host_http(method, url, headers, body, status, out, until, why)) return true;
            if (g_stop.load() || Clock::now() >= until) return false;
            MLR_LOGW(kTag, "Steam Cloud: a request through Android's HTTP stack failed (%s): trying Steam's HTTP client",
                     why.c_str());
        }
        return steam_http(method, url, headers, body, status, out, until);
    }

private:
    // Android's stack has no way to end a request, and none of its limits holds while a body is sent: the request has a
    // thread of its own, left behind when the player stops the upload or its time is up.
    static bool host_http(int method, const std::string& url, const Headers& headers, const std::string* body, int& status,
                          std::string& out, Clock::time_point until, std::string& why) {
        struct Exchange {
            HostHttpRequest req;
            HostHttpResponse resp;
            std::mutex mu;
            std::condition_variable cv;
            bool done = false;
        };
        const auto x = std::make_shared<Exchange>();
        const auto now = Clock::now();
        if (body) {
            until = std::min(until, now + std::chrono::seconds(kHostConnectSeconds + kStallSeconds +
                                                               static_cast<int64_t>(body->size() >> 13)));
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - now).count();
        x->req.method = method == kPut ? "PUT" : method == kGet ? "GET" : "POST";
        x->req.url = url;
        x->req.headers = headers;
        if (body) {
            if (std::none_of(headers.begin(), headers.end(), [](const auto& h) { return same(h.first, "Content-Type"); })) {
                x->req.headers.emplace_back("Content-Type", "application/octet-stream");
            }
            x->req.body.assign(body->begin(), body->end());
        }
        x->req.timeout_ms = static_cast<int>(std::clamp<long long>(left, 1000, kStallSeconds * 1000LL));
        x->req.connect_timeout_ms = std::min(x->req.timeout_ms, kHostConnectSeconds * 1000);
        x->req.follow_redirects = method == kGet;
        std::thread([x] {
            host_http_request(x->req, x->resp);
            std::lock_guard<std::mutex> lock(x->mu);
            x->done = true;
            x->cv.notify_all();
        }).detach();
        std::unique_lock<std::mutex> lock(x->mu);
        while (!x->done) {
            if (g_stop.load() || Clock::now() >= until) {
                why = "no answer in time";
                return false;
            }
            x->cv.wait_for(lock, std::chrono::milliseconds(50));
        }
        if (x->resp.error) {
            why = x->resp.message;
            return false;
        }
        status = x->resp.status;
        out.assign(x->resp.body.begin(), x->resp.body.end());
        return true;
    }

    bool steam_http(int method, const std::string& url, const Headers& headers, const std::string* body, int& status,
                    std::string& out, Clock::time_point until) {
        std::unique_lock<std::mutex> lock(pipe_mu_);
        const uint32_t h = fn<uint32_t, int, const char*>(http_, 0)(http_, method, url.c_str());
        if (!h) return false;
        fn<bool, uint32_t, uint32_t>(http_, 2)(http_, h, kStallSeconds);
        std::string type = "application/octet-stream";
        for (const auto& [name, value] : headers) {
            if (same(name, "Content-Type")) type = value;
            else fn<bool, uint32_t, const char*, const char*>(http_, 3)(http_, h, name.c_str(), value.c_str());
        }
        if (body && !fn<bool, uint32_t, const char*, const void*, uint32_t>(http_, 16)(
                        http_, h, type.c_str(), body->data(), static_cast<uint32_t>(body->size()))) {
            fn<bool, uint32_t>(http_, 14)(http_, h);
            return false;
        }
        uint64_t call = 0;
        bool answered = fn<bool, uint32_t, uint64_t*>(http_, 5)(http_, h, &call);
        // HTTPRequestCompleted_t (2101), packed to 4: request 0, context 4, success 12, status 16, body size 20.
        uint8_t done[24] = {};
        bool failed = false;
        while (answered && !c_.get_call_result(pipe_, call, done, sizeof(done), 2101, &failed)) {
            lock.unlock();
            answered = wait(until, false);
            lock.lock();
        }
        if (answered && !failed && done[12]) {
            std::memcpy(&status, done + 16, 4);
            uint32_t size = 0;
            fn<bool, uint32_t, uint32_t*>(http_, 11)(http_, h, &size);
            out.assign(size, '\0');
            if (size && !fn<bool, uint32_t, void*, uint32_t>(http_, 12)(http_, h, out.data(), size)) answered = false;
        } else {
            answered = false;
        }
        fn<bool, uint32_t>(http_, 14)(http_, h);
        return answered;
    }

    template <typename R, typename... A>
    static R (*fn(void* obj, int slot))(void*, A...) {
        return reinterpret_cast<R (*)(void*, A...)>((*static_cast<void***>(obj))[slot]);
    }
    void* generic(const char* version) {
        return fn<void*, int32_t, int32_t, const char*>(client_, 12)(client_, user_, pipe_, version);
    }
    // This pipe's callbacks taken (none is for this code), then a short sleep; false once `until` passed, or at the
    // player's stop unless `past_stop`.
    bool wait(Clock::time_point until, bool past_stop) {
        {
            std::lock_guard<std::mutex> lock(pipe_mu_);
            alignas(8) uint8_t msg[32];  // CallbackMsg_t
            while (c_.get_callback(pipe_, msg)) c_.free_last_callback(pipe_);
        }
        if (Clock::now() >= until || (!past_stop && g_stop.load())) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return true;
    }
    SteamClientCalls c_{};
    void* client_ = nullptr;
    void *rs_ = nullptr, *um_ = nullptr, *http_ = nullptr;
    int32_t pipe_ = 0, user_ = 0;
    uint64_t steam_id_ = 0, context_ = 0;
    std::mutex pipe_mu_;  // the pipe serves one call at a time; not held while an answer is awaited
    bool off_ = false;
};

struct Remote {
    std::string name, tail, sha, url;
    uint64_t size, time;
    const Mapping* map;
    uint32_t platforms;
};

std::atomic<CloudChoiceSink> g_choice_sink{nullptr};
std::atomic<CloudUploadSink> g_upload_sink{nullptr};
std::atomic<CloudHostRefreshSink> g_host_refresh_sink{nullptr};

bool refresh_steam_host() {
    const CloudHostRefreshSink sink = g_host_refresh_sink.load();
    return sink ? sink() : false;
}

// 0: the cloud's copies, 1: the phone's, -1: no answer. The question goes to the launcher as one line of tab-separated
// numbers: files, first download (0/1), cloud newest time, cloud bytes, phone newest time, phone bytes.
int ask_cloud_choice(const CloudChoiceInfo& i) {
    const CloudChoiceSink sink = g_choice_sink.load();
    if (!sink) return -1;
    char line[160];
    std::snprintf(line, sizeof(line), "%zu\t%d\t%llu\t%llu\t%llu\t%llu", i.files, i.first ? 1 : 0,
                  static_cast<unsigned long long>(i.cloud_time), static_cast<unsigned long long>(i.cloud_bytes),
                  static_cast<unsigned long long>(i.phone_time), static_cast<unsigned long long>(i.phone_bytes));
    return sink(line);
}

// How far the upload is, for the screen (steam_cloud.hpp).
void tell_upload(bool at_end, int file, size_t files) {
    const CloudUploadSink sink = g_upload_sink.load();
    if (!sink) return;
    char line[64];
    std::snprintf(line, sizeof(line), "%d\t%d\t%zu", at_end ? 1 : 0, file, files);
    sink(line);
}

// The launcher's rules file: written by its own Steam session while the game's start signs the Steam host in. Up to
// `wait_s` more for it; a ".err" file next to it says why there are none.
bool read_rules(const std::string& data_dir, Kv& ufs, int wait_s) {
    const fs::path file = fs::path(data_dir) / "steam_cloud_rules.vdf", err = fs::path(data_dir) / "steam_cloud_rules.err";
    const auto until = in(wait_s);
    std::error_code ec;
    while (!fs::exists(file, ec) && !fs::exists(err, ec)) {
        if (Clock::now() >= until) {
            MLR_LOGW(kTag, "Steam Cloud: the launcher wrote no save rules for the game in %d s: saves not synced", wait_s);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::string text;
    if (!fs::exists(file, ec)) {
        read_whole(err, text);
        MLR_LOGW(kTag, "Steam Cloud: the launcher could not read the game's save rules (%s): saves not synced",
                 text.c_str());
        return false;
    }
    Kv root;
    if (!read_whole(file, text) || !VdfText(text).parse(root)) {
        MLR_LOGW(kTag, "Steam Cloud: the save rules from the launcher could not be read: saves not synced");
        return false;
    }
    const Kv* u = root.get("ufs");
    if (!u) {
        MLR_LOGI(kTag, "Steam Cloud: the game has no Steam Cloud rules: saves not synced");
        return false;
    }
    ufs = *u;
    return true;
}

// What each file was when the phone and the cloud last had the same copy (downloaded, uploaded, or found the same): its
// SHA-1 by the cloud's name, folded to lower case, for one account. `sent`: what went up from here and has not been seen
// in the cloud at a later start yet, with the time it was given. File "steam_cloud.state" in the data folder:
// "machlator-cloud 1", "owner <steam id>", then "<sha1> <name>" and "up <sha1> <time> <name>" lines (versions before
// the upload pass over the latter).
struct Sent {
    std::string sha;
    uint64_t time;
};
struct State {
    uint64_t owner = 0;
    std::map<std::string, std::string> base;
    std::map<std::string, Sent> sent;
    void same_now(const std::string& key, const std::string& sha) {
        base[key] = sha;
        sent.erase(key);
    }
};

std::string fold(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Where the synced files are: by the game's rules in the home, Remote Storage's in a folder of the home, Remote Storage's in
// the Steam client's own folder. Each has a state of its own: what one place had says nothing of another.
enum class Place { kRules, kHome, kClient };

fs::path state_file(const std::string& data_dir, Place place) {
    return fs::path(data_dir) / (place == Place::kRules  ? "steam_cloud.state"
                                 : place == Place::kHome ? "steam_cloud_remote.state"
                                                         : "steam_cloud_client.state");
}

State load_state(const std::string& data_dir, uint64_t owner, Place place) {
    State st;
    st.owner = owner;
    std::ifstream f(state_file(data_dir, place));
    std::string line;
    if (!std::getline(f, line) || line != "machlator-cloud 1" || !std::getline(f, line) ||
        line != "owner " + std::to_string(owner)) {
        return st;  // none yet, or another account's: no base
    }
    while (std::getline(f, line)) {
        if (line.size() > 44 && line.compare(0, 3, "up ") == 0 && line[43] == ' ') {
            char* end = nullptr;
            const uint64_t time = std::strtoull(line.c_str() + 44, &end, 10);
            if (end && *end == ' ' && end[1]) st.sent[end + 1] = {line.substr(3, 40), time};
        } else if (line.size() > 41 && line[40] == ' ') {
            st.base[line.substr(41)] = line.substr(0, 40);
        }
    }
    return st;
}

void save_state(const std::string& data_dir, const State& st, Place place) {
    std::string s = "machlator-cloud 1\nowner " + std::to_string(st.owner) + "\n";
    for (const auto& [name, sha] : st.base) s += sha + " " + name + "\n";
    for (const auto& [name, up] : st.sent) s += "up " + up.sha + " " + std::to_string(up.time) + " " + name + "\n";
    const fs::path file = state_file(data_dir, place), part = file.string() + ".part";
    std::error_code ec;
    if (write_whole(part, s)) fs::rename(part, file, ec);
    else ec = std::make_error_code(std::errc::io_error);
    if (ec) MLR_LOGW(kTag, "Steam Cloud: %s could not be written", file.c_str());
}

std::string stamp() {
    const time_t t = ::time(nullptr);
    struct tm tm {};
    ::localtime_r(&t, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    return buf;
}

// The copies of replaced files, each as <folder>/<its path in the home>, in <data_dir>/steam-cloud-backup:
//   <time>/         the phone's, before the cloud's took their place;
//   <time>-cloud/   the cloud's the player gave up for the phone's (the phone never had them: kept for good);
//   <time>-steam/   copies in Valve's Remote Storage folder that no sync had seen, before others took their place;
//   cloud/<time>/   the cloud's before an upload took their place: the last kCloudBackups syncs that replaced some.
constexpr size_t kCloudBackups = 10;
constexpr const char* kPart = ".mlrcloud-part";

fs::path backup_root(const std::string& data_dir) { return fs::path(data_dir) / "steam-cloud-backup"; }

bool back_up(const fs::path& file, const fs::path& home, const fs::path& backup) {
    const fs::path to = backup / file.lexically_relative(home);
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    if (!ec) fs::copy_file(file, to, fs::copy_options::overwrite_existing, ec);
    return !ec;
}

// `data` as the file `to`, whole or not at all, with that time.
bool put_file(const fs::path& to, const std::string& data, uint64_t time) {
    std::error_code ec, ignored;
    fs::create_directories(to.parent_path(), ec);
    const fs::path part = to.string() + kPart;
    if (!write_whole(part, data)) {
        fs::remove(part, ignored);
        return false;
    }
    const struct timespec times[2] = {{static_cast<time_t>(time), 0}, {static_cast<time_t>(time), 0}};
    ::utimensat(AT_FDCWD, part.c_str(), times, 0);
    fs::rename(part, to, ec);
    if (ec) fs::remove(part, ignored);
    return !ec;
}

void drop_old_cloud_backups(const std::string& data_dir) {
    std::error_code ec;
    std::set<fs::path> all;
    for (auto it = fs::directory_iterator(backup_root(data_dir) / "cloud", ec); !ec && it != fs::directory_iterator();
         it.increment(ec)) {
        const std::string name = it->path().filename().string();
        const bool ours = name.size() == 15 && name[8] == '-' &&
                          std::all_of(name.begin(), name.end(), [](char c) { return c == '-' || (c >= '0' && c <= '9'); });
        std::error_code e2;
        if (ours && it->is_directory(e2)) all.insert(it->path());
    }
    while (all.size() > kCloudBackups) {
        fs::remove_all(*all.begin(), ec);
        all.erase(all.begin());
    }
}

// What the start learned, for the upload after the game.
struct Session {
    std::string data_dir;
    fs::path home;
    uint32_t appid = 0;
    bool upload = false;
    std::vector<Mapping> maps;  // empty: the start did not get as far as the rules
    uint64_t owner = 0;
    bool ufs = false;  // the game has no Auto-Cloud rules and keeps its saves in Remote Storage
    std::set<std::string> cloud_names;  // ufs: what the cloud had when it was last listed, folded
    fs::path mirror;                    // ufs: Valve's copy of those files in the Steam client's home; empty without one
    bool mirror_changed = false;        // this start wrote files into the Steam client's home
    bool direct = false;  // ufs: no folder of the home has those files, `home` is the Steam client's own folder of them
    Place place() const { return direct ? Place::kClient : ufs ? Place::kHome : Place::kRules; }
};
// Neither is ever destroyed: the game may end on any thread, while the process already ends.
Session& session() {
    static auto* s = new Session;
    return *s;
}
std::mutex& sync_mutex() {
    static auto* m = new std::mutex;
    return *m;
}

// Valve's Remote Storage copy of a save becomes `body`. `known`: the SHA-1 of the copy both sides last had; another one found
// there was seen by no sync and is put aside first.
void mirror_put(Session& s, const std::string& tail, const std::string& body, uint64_t time, const std::string& known,
                const std::string& now) {
    if (s.mirror.empty()) return;
    const fs::path to = resolve(s.mirror, tail);
    std::string old;
    const bool had = read_whole(to, old);
    if (had && old == body) return;
    if ((had && sha1_hex(old) != known && !put_file(backup_root(s.data_dir) / (now + "-steam") / tail, old, time)) ||
        !put_file(to, body, time)) {
        MLR_LOGW(kTag, "Steam Cloud: %s could not be put in the Steam client's Remote Storage copy", tail.c_str());
        return;
    }
    s.mirror_changed = true;
    MLR_LOGI(kTag, "Steam Cloud: %s in Valve's Remote Storage copy differs from the game and the cloud: updated it there",
             tail.c_str());
}

// The game's files in its Steam Cloud. `files`: those the Mac rules place in the home; `others`: the names of the rest
// (no rule for them, for other systems only, listed twice, not usable as a path). They are in the cloud all the same, so
// nothing from here may go up under such a name.
struct Listing {
    std::vector<Remote> files;
    std::map<std::string, size_t> at;  // folded name -> its place in `files`
    std::set<std::string> others;
    uint64_t total = 0, seen = 0;
    size_t unmapped = 0, other_system = 0;
    bool whole() const { return seen == total; }
    const Remote* find(const std::string& key) const {
        const auto it = at.find(key);
        return it == at.end() ? nullptr : &files[it->second];
    }
};

bool plain(const std::string& s) {
    return std::none_of(s.begin(), s.end(), [](char ch) { return static_cast<unsigned char>(ch) < 0x20; });
}

// Remote Storage games (no Auto-Cloud rules) write working copies next to their saves: *.tmp, *.backup, *.pre-repair and
// *.corrupt (with a stamp). They belong to the device, not to the cloud: only the files the game itself keeps there go up.
bool junk_ufs(const std::string& rel) {
    const fs::path p(rel);
    const std::string name = p.filename().string();
    const std::string ext = p.extension().string();
    if (ext == ".tmp" || ext == ".backup" || ext == ".pre-repair") return true;
    return name.find(".corrupt") != std::string::npos;
}

// Page by page. False when Steam does not answer or an answer cannot be read.
bool list_cloud(Client& steam, uint32_t appid, const std::vector<Mapping>& maps, Listing& out, bool ufs = false) {
    for (;;) {
        std::string body;
        pb_num(body, 1, appid);
        pb_num(body, 2, 1);    // extended details
        pb_num(body, 3, 500);  // count
        pb_num(body, 4, out.seen);
        Fields answer;
        const int r = steam.call("Cloud.EnumerateUserFiles#1", body, answer, in(60));
        if (r != 1) {
            MLR_LOGW(kTag, "Steam Cloud: the game's files could not be listed (EResult %d): saves not synced", r);
            return false;
        }
        out.total = answer.num(2);
        const std::vector<std::string> page = answer.all(1);
        for (const std::string& raw : page) {
            Fields f;
            if (!pb_decode(raw, f)) {
                MLR_LOGW(kTag, "Steam Cloud: a listing of the game's files could not be read: saves not synced");
                return false;
            }
            // CCloud_UserFile: 3 filename, 4 timestamp, 5 size, 6 url, 9 platforms, 10 sha1.
            Remote c{f.str(3), "", fold(f.str(10)), f.str(6), f.num(5), f.num(4), nullptr, platform_mask(f.all(9))};
            const std::string key = fold(c.name);
            if (ufs && junk_ufs(c.name)) {
                out.others.insert(key);
                continue;
            }
            if (!(c.platforms & kMacOS)) {
                ++out.other_system;
                out.others.insert(key);
                continue;
            }
            for (const Mapping& m : maps) {
                if (c.name.size() <= m.prefix.size() || strncasecmp(c.name.c_str(), m.prefix.c_str(), m.prefix.size()) != 0) {
                    continue;
                }
                const std::string tail = c.name.substr(m.prefix.size());
                if (!matches(m, tail)) continue;
                c.map = &m;
                c.tail = tail;
                break;
            }
            if (!c.map || !safe_rel(c.tail) || c.tail.back() == '/' || c.sha.size() != 40 || c.size > kMaxFile ||
                !plain(c.tail)) {
                if (out.unmapped++ < 5) {
                    MLR_LOGI(kTag, "Steam Cloud: %s: no rule places it in the Mac home, left out", c.name.c_str());
                }
                out.others.insert(key);
                continue;
            }
            if (!out.at.emplace(key, out.files.size()).second) {
                MLR_LOGW(kTag, "Steam Cloud: %s is in the cloud twice: only the first is used", c.name.c_str());
                out.others.insert(key);
                continue;
            }
            out.files.push_back(std::move(c));
        }
        out.seen += page.size();
        if (page.empty() || out.seen >= out.total) break;
    }
    MLR_LOGI(kTag, "Steam Cloud: %llu file(s) in the game's cloud, %zu for the Mac home, %zu without a rule for it, "
             "%zu for other systems only", static_cast<unsigned long long>(out.total), out.files.size(), out.unmapped,
             out.other_system);
    return true;
}

// The cloud's copy of a file, whole and with the contents the listing names.
bool fetch(Client& steam, const Remote& c, std::string& body) {
    int status = 0;
    body.clear();
    if (c.size > 0 && (!steam.http(kGet, c.url, {}, nullptr, status, body, in(120 + static_cast<int64_t>(c.size >> 13)),
                                   c.size) || status != 200)) {
        MLR_LOGW(kTag, "Steam Cloud: %s could not be downloaded (HTTP %d)", c.name.c_str(), status);
        return false;
    }
    if (body.size() != c.size || sha1_hex(body) != c.sha) {
        MLR_LOGW(kTag, "Steam Cloud: %s arrived damaged (%zu of %llu bytes): not taken", c.name.c_str(), body.size(),
                 static_cast<unsigned long long>(c.size));
        return false;
    }
    return true;
}

fs::path place(const Session& s, const Remote& c) {
    return resolve(s.home, (c.map->mac.empty() ? "" : c.map->mac + "/") + c.tail);
}

// A file of the game's Remote Storage goes to the Steam client by the call the game itself would make: the client lists it for
// the game at once. What is put in the client's folder without it, it sees only after a start of its own.
bool give_client(Session& s, Client& steam, const Remote& c, bool here, const std::string& body) {
    if (!here && steam.storage_has(c.name)) {
        s.upload = false;
        MLR_LOGW(kTag, "Steam Cloud: the Steam client has a %s that is not in ~/%s: left as it is, nothing is uploaded", c.name.c_str(),
                 s.home.c_str());
        return false;
    }
    if (steam.storage_put(c.name, body)) {
        std::error_code ec;
        if (!fs::is_regular_file(place(s, c), ec)) {
            s.upload = false;
            MLR_LOGW(kTag, "Steam Cloud: the Steam client took %s, but does not keep it in %s: nothing is uploaded", c.name.c_str(),
                     s.home.c_str());
        }
        return true;
    }
    MLR_LOGW(kTag, "Steam Cloud: the Steam client did not take %s: put in its folder instead", c.name.c_str());
    if (!put_file(place(s, c), body, c.time)) return false;
    s.mirror_changed = true;
    return true;
}

// The start's first half: the cloud's changes come down. `kept`: files whose copy in the cloud was put aside for good
// here, because the player kept the phone's.
void download(Session& s, Client& steam, const Listing& cloud, State& state, std::set<std::string>& kept) {
    const auto t0 = Clock::now();
    const std::string now = stamp();
    const fs::path backup = backup_root(s.data_dir) / now;
    size_t got = 0, same_here = 0, kept_here = 0, failed = 0, backed_up = 0;
    uint64_t bytes = 0;

    // 1. What each file needs. Which side changed since both last had the same copy (the base): the cloud only -> the
    // cloud's is taken; the phone only -> its copy stays; both, or no base yet while the phone has its own copy (the
    // first download over the game's own saves) -> contested: the player chooses for all of them at once. A file that
    // went up from here and is another one in the cloud now, no newer than what was sent, did not stay there: contested
    // too. (Newer: another device went on from it, and its copy is taken.)
    enum class Need { kTake, kKeep, kContested };
    struct Plan {
        const Remote* c;
        fs::path to;
        std::string key;
        bool here;
        Need need;
        uint64_t phone_time, phone_size;
    };
    std::vector<Plan> plans;
    size_t contested = 0;
    bool any_base = false;
    CloudChoiceInfo info{};
    const auto known = [&](const std::string& key) {
        const auto b = state.base.find(key);
        return b == state.base.end() ? std::string() : b->second;
    };
    for (const Remote& c : cloud.files) {
        Plan p{&c, place(s, c), fold(c.name), false, Need::kTake, 0, 0};
        std::error_code ec;
        p.here = fs::is_regular_file(p.to, ec);
        if (p.here) {
            std::string local_sha;
            struct stat st {};
            if (::stat(p.to.c_str(), &st) != 0 || !sha1_file(p.to, local_sha)) {
                ++failed;
                MLR_LOGW(kTag, "Steam Cloud: %s could not be read: left as it is", p.to.c_str());
                continue;
            }
            if (local_sha == c.sha) {
                ++same_here;
                std::string body;
                if (!s.mirror.empty() && read_whole(p.to, body)) mirror_put(s, c.tail, body, c.time, known(p.key), now);
                state.same_now(p.key, c.sha);
                continue;
            }
            const auto b = state.base.find(p.key);
            any_base = any_base || b != state.base.end();
            const bool phone_changed = b == state.base.end() || b->second != local_sha;
            const bool cloud_changed = b == state.base.end() || b->second != c.sha;
            const auto up = state.sent.find(p.key);
            const bool lost = up != state.sent.end() && up->second.sha != c.sha && c.time <= up->second.time;
            if (lost) {
                MLR_LOGW(kTag, "Steam Cloud: %s was uploaded from here, but the cloud has another copy that is no newer",
                         c.name.c_str());
            }
            p.phone_time = static_cast<uint64_t>(st.st_mtime);
            p.phone_size = static_cast<uint64_t>(st.st_size);
            if (cloud_changed && (phone_changed || lost)) {
                p.need = Need::kContested;
                ++contested;
                info.cloud_time = std::max(info.cloud_time, c.time);
                info.cloud_bytes += c.size;
                info.phone_time = std::max(info.phone_time, p.phone_time);
                info.phone_bytes += p.phone_size;
            } else if (phone_changed) {
                p.need = Need::kKeep;
            }
        }
        plans.push_back(std::move(p));
    }

    // 2. The player's choice for the contested files, asked once on the game's start screen. Without an answer (no
    // screen to ask, the game closed) the phone's copies stay: nothing is replaced unasked, here or in the cloud.
    bool take_cloud = false, kept_by_player = false;
    if (contested) {
        info.files = contested;
        info.first = !any_base;
        const int answer = ask_cloud_choice(info);
        take_cloud = answer == 0;
        kept_by_player = answer == 1;
        MLR_LOGI(kTag, "Steam Cloud: %zu file(s) differ here and in the cloud%s (cloud newest %llu, %llu bytes; phone "
                 "newest %llu, %llu bytes): %s", contested, info.first ? " at the first download" : "",
                 static_cast<unsigned long long>(info.cloud_time), static_cast<unsigned long long>(info.cloud_bytes),
                 static_cast<unsigned long long>(info.phone_time), static_cast<unsigned long long>(info.phone_bytes),
                 answer == 0   ? "the player took the cloud's"
                 : answer == 1 ? "the player kept the phone's"
                               : "no answer, the phone's kept");
    }

    // 3. The downloads.
    for (const Plan& p : plans) {
        const Remote& c = *p.c;
        const std::string base = known(p.key);
        std::string body;
        if (p.need == Need::kKeep || (p.need == Need::kContested && !take_cloud)) {
            ++kept_here;
            if (p.need == Need::kContested && kept_by_player) {
                // The player saw the cloud's copy and kept this one: it is not asked again until the cloud's changes,
                // and this one goes up. The cloud's is put aside first; without that the question comes again.
                if (s.upload) {
                    const fs::path aside = backup_root(s.data_dir) / (now + "-cloud") / p.to.lexically_relative(s.home);
                    if (!fetch(steam, c, body) || !put_file(aside, body, c.time)) {
                        ++failed;
                        MLR_LOGW(kTag, "Steam Cloud: %s: the cloud's copy could not be put aside: neither side is touched",
                                 c.tail.c_str());
                        continue;
                    }
                    kept.insert(p.key);
                }
                state.same_now(p.key, c.sha);
            }
            if (!s.mirror.empty() && read_whole(p.to, body)) mirror_put(s, c.tail, body, p.phone_time, base, now);
            MLR_LOGI(kTag, "Steam Cloud: %s: the phone's copy kept (%s)", c.tail.c_str(),
                     p.need == Need::kKeep ? "changed on the phone only"
                     : kept_by_player      ? "the player's choice"
                                           : "no choice made");
            continue;
        }
        if (!fetch(steam, c, body)) {
            ++failed;
            continue;
        }
        if (p.here) {
            if (!back_up(p.to, s.home, backup)) {
                ++failed;
                MLR_LOGW(kTag, "Steam Cloud: %s could not be backed up: the phone's copy kept", p.to.c_str());
                continue;
            }
            ++backed_up;
        }
        if (s.direct ? !give_client(s, steam, c, p.here, body) : !put_file(p.to, body, c.time)) {
            ++failed;
            MLR_LOGW(kTag, "Steam Cloud: %s could not be written", p.to.c_str());
            continue;
        }
        mirror_put(s, c.tail, body, c.time, base, now);
        ++got;
        bytes += c.size;
        state.same_now(p.key, c.sha);
        MLR_LOGI(kTag, "Steam Cloud: %s downloaded (%llu bytes)%s", c.tail.c_str(),
                 static_cast<unsigned long long>(c.size), p.here ? ", the phone's older copy backed up" : "");
    }
    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    MLR_LOGI(kTag, "Steam Cloud: done in %.1f s: %zu downloaded (%llu bytes), %zu already the same, %zu changed on the "
             "phone and kept, %zu failed%s%s", secs, got, static_cast<unsigned long long>(bytes), same_here, kept_here,
             failed, backed_up ? "; the phone's replaced copies backed up in " : "", backed_up ? backup.c_str() : "");
}

// --- the upload: the phone's changes go to the game's Steam Cloud ----------------------------------------------------
// Written for Android by timyang2005 (pull request 133) after the Linux host's sync (linux/host/host_autocloud.cpp).
// Nothing is ever deleted in the cloud, and nothing in it is replaced before its copy is on the phone.

struct Local {
    const Mapping* map;
    fs::path path;
    std::string name, key, sha;
    uint64_t time, size;
};

// The home's files the rules take, each under one name: a file two rules name goes by the one the cloud knows, else by
// the first rule's. Files whose names differ only in case are one file to Steam: neither is taken. `newest`: the latest
// change among them, in ns.
//
// A game with Remote Storage says itself which files are its cloud's: those the cloud has, and those Valve's copy has (a save
// made in this session). What else lies in the same folder - logs, screenshots, caches - stays here: `not_own` of them. In the
// Steam client's own folder there is nothing else.
std::vector<Local> list_local(const Session& s, const Listing* cloud, int64_t& newest, size_t* not_own = nullptr) {
    std::vector<Local> out;
    std::set<std::string> own;
    if (s.ufs) {
        own = s.cloud_names;
        std::error_code ec;
        for (auto it = s.mirror.empty() ? fs::recursive_directory_iterator()
                                        : fs::recursive_directory_iterator(s.mirror, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            std::error_code e2;
            if (it->is_regular_file(e2)) own.insert(fold(it->path().lexically_relative(s.mirror).generic_string()));
        }
    }
    std::map<fs::path, size_t> by_path;
    std::set<std::string> keys, twins;
    newest = 0;
    for (const Mapping& m : s.maps) {
        const fs::path dir = resolve(s.home, m.mac);
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) continue;
        for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (!m.recursive) it.disable_recursion_pending();
            struct stat st {};
            if (::lstat(it->path().c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            const std::string rel = it->path().lexically_relative(dir).generic_string();
            if (!safe_rel(rel) || !plain(rel) || !matches(m, rel) || fs::path(rel).extension() == kPart) continue;
            const std::string name = m.prefix + rel, key = fold(name);
            if (s.ufs && (junk_ufs(rel) || (!s.direct && !own.count(key)))) {
                if (not_own) ++*not_own;
                continue;
            }
            if (const auto had = by_path.find(it->path()); had != by_path.end()) {
                Local& l = out[had->second];
                if (cloud && !cloud->find(l.key) && cloud->find(key)) {
                    l.map = &m;
                    l.name = name;
                    l.key = key;
                }
                continue;
            }
            if (!keys.insert(key).second) {
                twins.insert(key);
                continue;
            }
            Local l{&m, it->path(), name, key, "", static_cast<uint64_t>(st.st_mtime), static_cast<uint64_t>(st.st_size)};
            if (l.size > kMaxFile || !sha1_file(l.path, l.sha)) {
                MLR_LOGW(kTag, "Steam Cloud upload: %s could not be read: not uploaded", l.path.c_str());
                continue;
            }
            newest = std::max<int64_t>(newest, int64_t{st.st_mtim.tv_sec} * 1000000000 + st.st_mtim.tv_nsec);
            by_path.emplace(l.path, out.size());
            out.push_back(std::move(l));
        }
    }
    for (const std::string& key : twins) {
        MLR_LOGW(kTag, "Steam Cloud upload: %s is here twice, spelled differently: neither is uploaded", key.c_str());
        out.erase(std::remove_if(out.begin(), out.end(), [&](const Local& l) { return l.key == key; }), out.end());
    }
    std::sort(out.begin(), out.end(), [](const Local& a, const Local& b) { return a.key < b.key; });
    return out;
}

// The batch this phone has open, by its number: Steam takes no other upload of the game's cloud, from any device, until
// it is completed or about half an hour passed.
fs::path batch_file(const std::string& data_dir) { return fs::path(data_dir) / "steam_cloud.batch"; }

// `ok`: all its files went up. Its record goes once Steam closed it (1) or has no such batch open (9); else it stays for
// the next start.
int complete_batch(Client& steam, const Session& s, uint64_t batch, bool ok) {
    std::string body;
    pb_num(body, 1, s.appid);
    pb_num(body, 2, batch);
    pb_num(body, 3, ok ? 1 : 2);
    Fields done;
    const int r = steam.call("Cloud.CompleteAppUploadBatchBlocking#1", body, done, in(20), true);
    std::error_code ec;
    if (r == 1 || r == 9) fs::remove(batch_file(s.data_dir), ec);
    return r;
}

// A batch a killed process left open is closed as failed (the files committed in it stay). False while it may still be
// open: no other is begun over its record.
bool close_left_batch(Client& steam, const Session& s) {
    const fs::path file = batch_file(s.data_dir);
    std::string raw;
    std::error_code ec;
    if (!fs::exists(file, ec)) return true;
    const uint64_t batch = read_whole(file, raw) ? std::strtoull(raw.c_str(), nullptr, 10) : 0;
    const int r = batch ? complete_batch(steam, s, batch, false) : 9;
    if (r == 1) {
        MLR_LOGI(kTag, "Steam Cloud upload: an upload cut short here was closed");
        return true;
    }
    if (r == 9) {
        fs::remove(file, ec);
        return true;
    }
    struct stat st {};
    if (::stat(file.c_str(), &st) == 0 && ::time(nullptr) - st.st_mtime > 3600) {  // Steam gave it up by itself
        fs::remove(file, ec);
        return true;
    }
    MLR_LOGW(kTag, "Steam Cloud upload: an upload cut short here could not be closed (EResult %d): nothing uploaded now", r);
    return false;
}

std::string raw_sha(const std::string& hex) {
    std::string out;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        out += static_cast<char>(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16));
    }
    return out;
}

// kNoAnswer: the network is gone, or the player stopped it. kNotSent: not begun, because of that.
enum class Put { kDone, kFailed, kNoAnswer, kNotSent };

// One file in an open batch.
Put put_in_batch(Client& steam, const Session& s, uint64_t batch, const Local& l, const std::string& name,
                 uint32_t platforms) {
    std::string data;
    if (!read_whole(l.path, data) || sha1_hex(data) != l.sha) {
        MLR_LOGW(kTag, "Steam Cloud upload: %s changed or could not be read: not uploaded", name.c_str());
        return Put::kFailed;
    }
    const std::string sha = raw_sha(l.sha);
    std::string req;
    pb_num(req, 1, s.appid);
    pb_num(req, 2, data.size());
    pb_num(req, 3, data.size());
    pb_str(req, 4, sha);
    pb_num(req, 5, l.time);
    pb_str(req, 6, name);
    pb_num(req, 7, platforms);
    pb_num(req, 10, 0);
    pb_num(req, 13, batch);
    Fields f;
    if (const int r = steam.call("Cloud.ClientBeginFileUpload#1", req, f, in(60)); r != 1) {
        MLR_LOGW(kTag, "Steam Cloud upload: %s could not be uploaded (EResult %d)", name.c_str(), r);
        return r == 0 ? Put::kNoAnswer : Put::kFailed;
    }
    bool sent = !f.num(1), answered = true;
    if (!sent) MLR_LOGW(kTag, "Steam Cloud upload: %s: Steam asked for an encrypted upload, not made here", name.c_str());
    for (const std::string& raw : sent ? f.all(2) : std::vector<std::string>()) {
        // 1 host, 2 path, 3 https, 4 method, 5 headers, 6 offset, 7 length, 8 a body to send instead.
        Fields part;
        if (!pb_decode(raw, part)) {
            sent = false;
            break;
        }
        Headers headers;
        for (const std::string& h : part.all(5)) {
            Fields hf;
            if (pb_decode(h, hf)) headers.emplace_back(hf.str(1), hf.str(2));
        }
        const uint64_t off = part.num(6), len = part.num(7, data.size());
        if (!part.has(8) && (off > data.size() || len > data.size() - off)) {
            sent = false;
            break;
        }
        const std::string body = part.has(8) ? part.str(8) : data.substr(off, len);
        int status = 0;
        std::string reply;
        answered = steam.http(static_cast<int>(part.num(4, kPut)),
                              (part.num(3, 1) ? "https://" : "http://") + part.str(1) + part.str(2), headers, &body,
                              status, reply, in(600 + static_cast<int64_t>(body.size() >> 13)));
        sent = answered && status >= 200 && status < 300;
        if (!sent) {
            MLR_LOGW(kTag, "Steam Cloud upload: %s could not be uploaded (HTTP %d)", name.c_str(), status);
            break;
        }
    }
    if (g_stop.load()) return Put::kNoAnswer;  // the batch is closed as failed, which drops the file
    std::string commit;
    pb_num(commit, 1, sent ? 1 : 0);
    pb_num(commit, 2, s.appid);
    pb_str(commit, 3, sha);
    pb_str(commit, 4, name);
    Fields c;
    const int r = steam.call("Cloud.ClientCommitFileUpload#1", commit, c, in(30), true);
    if (sent && r == 1 && c.num(1)) return Put::kDone;
    if (sent) MLR_LOGW(kTag, "Steam Cloud upload: %s was not taken by Steam (EResult %d)", name.c_str(), r);
    return !answered || r == 0 ? Put::kNoAnswer : Put::kFailed;
}

// Transfers under way at once, when the largest has `biggest` bytes: what they wait for is mostly the servers' answers.
size_t at_once(uint64_t biggest) {
#ifdef MLR_STEAM_CLOUD_TEST
    if (const char* n = std::getenv("CLOUD_AT_ONCE")) return std::strtoul(n, nullptr, 10);
#endif
    return biggest > kLarge ? 1 : 4;
}

// job(0) ... job(count - 1), up to `workers` at once, begun in that order. None is begun after one returned false, or
// after the player's stop.
template <typename F>
void side_by_side(size_t count, size_t workers, const F& job) {
    std::atomic<size_t> next{0};
    const auto work = [&] {
        while (!g_stop.load()) {
            const size_t i = next.fetch_add(1);
            if (i >= count) return;
            if (!job(i)) next = count;
        }
    };
    std::vector<std::thread> more;
    for (size_t n = std::min(count, workers); n > 1; --n) more.emplace_back(work);
    work();
    for (std::thread& t : more) t.join();
}

void upload(const Session& s, Client& steam, const Listing& cloud, State& state, const std::set<std::string>& kept,
            bool at_end) {
    const auto t0 = Clock::now();
    if (!close_left_batch(steam, s)) return;
    // Without the whole list a file of the cloud looks like one that is not there, and would be written over unseen.
    if (!cloud.whole()) {
        MLR_LOGW(kTag, "Steam Cloud upload: Steam listed %llu of the game's %llu files: nothing uploaded",
                 static_cast<unsigned long long>(cloud.seen), static_cast<unsigned long long>(cloud.total));
        return;
    }
    // 1. What goes up: what changed here only, and what the cloud does not have. The rest waits for the next start, where
    // the player is asked or the cloud's copy is taken - with its whole folder, since a save may be several files.
    struct Up {
        const Local* l;
        const Remote* c;  // nullptr: new
    };
    int64_t newest = 0;
    size_t not_own = 0;
    const std::vector<Local> local = list_local(s, &cloud, newest, &not_own);
    if (not_own) {
        MLR_LOGI(kTag, "Steam Cloud upload: %zu other file(s) in the saves' folder are not in the game's Remote Storage: they "
                 "stay on the phone", not_own);
    }
    const auto folder = [](const std::string& key) { return key.substr(0, key.rfind('/') + 1); };
    std::map<std::string, std::vector<Up>> groups;
    std::set<std::string> waiting;
    size_t same_here = 0, left = 0, files = 0, done = 0;
    for (const Local& l : local) {
        if (cloud.others.count(l.key)) {
            ++left;
            MLR_LOGI(kTag, "Steam Cloud upload: %s: the cloud has a file of that name for another use: left alone",
                     l.name.c_str());
            continue;
        }
        const Remote* c = cloud.find(l.key);
        if (c && c->sha == l.sha) {
            ++same_here;
            state.base[l.key] = l.sha;
            if (const auto had = state.sent.find(l.key); had != state.sent.end() && had->second.sha != l.sha) {
                state.sent.erase(had);
            }
            continue;
        }
        const auto b = state.base.find(l.key);
        if (!c && b != state.base.end() && b->second == l.sha) {
            MLR_LOGI(kTag, "Steam Cloud upload: %s is gone from the cloud and unchanged here: kept on the phone only",
                     l.name.c_str());
            continue;
        }
        if (c && (b == state.base.end() || b->second != c->sha)) {
            ++left;
            waiting.insert(folder(l.key));
            MLR_LOGI(kTag, "Steam Cloud upload: %s is another one in the cloud: left for the next start", l.name.c_str());
            continue;
        }
        groups[folder(l.key)].push_back({&l, c});
    }
    for (const std::string& g : waiting) {
        if (const auto it = groups.find(g); it != groups.end()) {
            left += it->second.size();
            MLR_LOGI(kTag, "Steam Cloud upload: %zu more file(s) of %s wait with it", it->second.size(), g.c_str());
            groups.erase(it);
        }
    }
    for (const auto& [name, ups] : groups) files += ups.size();
    if (!files) {
        MLR_LOGI(kTag, "Steam Cloud upload: nothing to upload (%zu already the same, %zu left)", same_here, left);
        return;
    }
    tell_upload(at_end, 0, files);
    struct Told {  // the start screen goes on
        bool at_end;
        ~Told() {
            if (!at_end) tell_upload(false, -1, 0);
        }
    } told{at_end};

    // 2. The cloud's copies that will be replaced, onto the phone. One that cannot be had: nothing goes up this time.
    const fs::path backup = backup_root(s.data_dir) / "cloud" / stamp();
    struct Copy {
        const Remote* c;
        fs::path to;
    };
    std::vector<Copy> copies;
    uint64_t biggest = 0;
    for (const auto& [name, ups] : groups) {
        for (const Up& u : ups) {
            if (!u.c || kept.count(u.l->key)) continue;
            copies.push_back({u.c, backup / u.l->path.lexically_relative(s.home)});
            biggest = std::max(biggest, u.c->size);
        }
    }
    std::atomic<size_t> backed_up{0};
    side_by_side(copies.size(), at_once(biggest), [&](size_t i) {
        const Copy& it = copies[i];
        std::string body;
        if (!fetch(steam, *it.c, body) || !put_file(it.to, body, it.c->time)) {
            MLR_LOGW(kTag, "Steam Cloud upload: the cloud's %s could not be kept here first", it.c->name.c_str());
            return false;
        }
        ++backed_up;
        return true;
    });
    if (backed_up < copies.size()) {
        MLR_LOGW(kTag, "Steam Cloud upload: %zu of the cloud's %zu replaced copies kept here first: nothing uploaded%s",
                 backed_up.load(), copies.size(), g_stop.load() ? " (stopped by the player)" : "");
        return;
    }
    if (backed_up) drop_old_cloud_backups(s.data_dir);

    // 3. A batch per folder.
    uint64_t free = 0, bytes_up = 0;
    const bool quota = steam.available(free);
    size_t up = 0, failed = 0;
    for (const auto& [group, ups] : groups) {
        if (g_stop.load()) break;
        uint64_t bytes = 0, replaced = 0;
        for (const Up& u : ups) {
            bytes += u.l->size;
            if (u.c) replaced += u.c->size;
        }
        if (quota && bytes > free + replaced) {
            MLR_LOGW(kTag, "Steam Cloud upload: the files of %s (%llu bytes) do not fit the game's Steam Cloud (%llu "
                     "bytes free): not uploaded", group.c_str(), static_cast<unsigned long long>(bytes),
                     static_cast<unsigned long long>(free));
            failed += ups.size();
            continue;
        }
        // The cloud's own spelling of a name it has.
        const auto name = [](const Up& u) -> const std::string& { return u.c ? u.c->name : u.l->name; };
        std::string begin;
        pb_num(begin, 1, s.appid);
        pb_str(begin, 2, "machlator-android");
        for (const Up& u : ups) pb_str(begin, 3, name(u));
        Fields b;
        // Not given up at the player's stop: a batch begun without its number known could not be closed.
        if (const int r = steam.call("Cloud.BeginAppUploadBatch#1", begin, b, in(30), true); r != 1) {
            MLR_LOGW(kTag, "Steam Cloud upload: the upload of %s could not begin (EResult %d%s): left for the next start",
                     group.c_str(), r, r == 108 ? ", another device's upload is open" : "");
            break;
        }
        const uint64_t batch = b.num(1);
        if (!write_whole(batch_file(s.data_dir), std::to_string(batch) + "\n")) {
            MLR_LOGW(kTag, "Steam Cloud upload: %s could not be written: nothing uploaded",
                     batch_file(s.data_dir).c_str());
            complete_batch(steam, s, batch, false);
            break;
        }
        // Several files of the batch at once; what became of them is recorded in the batch's order.
        std::vector<Put> results(ups.size(), Put::kNotSent);
        uint64_t largest = 0;
        for (const Up& u : ups) largest = std::max(largest, u.l->size);
        std::mutex telling;
        side_by_side(ups.size(), at_once(largest), [&](size_t i) {
            {
                std::lock_guard<std::mutex> lock(telling);
                tell_upload(at_end, static_cast<int>(++done), files);
            }
            const Up& u = ups[i];
            results[i] = put_in_batch(steam, s, batch, *u.l, name(u), u.c ? u.c->platforms : u.l->map->platforms);
            return results[i] != Put::kNoAnswer;
        });
        bool all = true, answered = true;
        for (size_t i = 0; i < ups.size(); ++i) {
            const Up& u = ups[i];
            if (results[i] != Put::kDone) {
                all = false;
                if (results[i] == Put::kNoAnswer) answered = false;
                if (results[i] != Put::kNotSent) ++failed;
                continue;
            }
            ++up;
            bytes_up += u.l->size;
            state.base[u.l->key] = u.l->sha;
            state.sent[u.l->key] = {u.l->sha, u.l->time};
            MLR_LOGI(kTag, "Steam Cloud upload: %s uploaded (%llu bytes)%s", name(u).c_str(),
                     static_cast<unsigned long long>(u.l->size), u.c ? ", the cloud's older copy backed up" : "");
        }
        const int r = complete_batch(steam, s, batch, all);
        save_state(s.data_dir, state, s.place());
        if (r != 1 && r != 9) {  // its record is kept: no other batch is begun over it
            MLR_LOGW(kTag, "Steam Cloud upload: the upload of %s could not be closed (EResult %d)", group.c_str(), r);
            break;
        }
        if (!answered) break;
        free = free + replaced > bytes ? free + replaced - bytes : 0;
    }
    const double secs = std::chrono::duration<double>(Clock::now() - t0).count();
    MLR_LOGI(kTag, "Steam Cloud upload: %s in %.1f s: %zu of %zu uploaded (%llu bytes), %zu failed, %zu already the same, "
             "%zu left for the next start%s%s", g_stop.load() ? "stopped by the player" : "done", secs, up, files,
             static_cast<unsigned long long>(bytes_up), failed, same_here, left + files - up - failed,
             backed_up ? "; the cloud's replaced copies backed up in " : "", backed_up ? backup.c_str() : "");
}

// A game with no Auto-Cloud save rules may still use Steam's old Remote Storage (ISteamRemoteStorage, "UFS"): the
// cloud's names are paths below a folder the game chose in the home (Slay the Spire 2:
// Library/Application Support/SlayTheSpire2/steam/<steamid>/profile1/saves/...). Where that folder is can be seen from
// the files already in the home whose paths end in the cloud's names: the one with most of them. Of two alike (a game that
// keeps copies of its saves) the one named after the Steam account, else neither: files are written there.
bool find_name_root(const fs::path& home, const std::vector<Remote>& cloud, uint64_t steam_id, std::string& root) {
    std::map<std::string, std::string> names;  // folded cloud name -> itself
    for (const Remote& c : cloud) {
        if (safe_rel(c.name) && c.name.back() != '/' && plain(c.name)) names.emplace(fold(c.name), c.name);
    }
    if (names.empty()) return false;
    std::map<std::string, std::set<std::string>> hits;  // folder in the home -> cloud names found under it
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(home, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const std::string base = it->path().filename().string();
        std::error_code e2;
        if (it->is_directory(e2)) {
            if (same(base, "shader_cache") || same(base, "cache") || same(base, "caches") || same(base, "tmp") ||
                same(base, "logs") || same(base, ".cache")) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(e2)) continue;
        const std::string rel = fold(it->path().lexically_relative(home).generic_string());
        if (rel.size() < 2) continue;
        for (size_t pos = 0; pos < rel.size(); ++pos) {
            if (pos && rel[pos - 1] != '/') continue;
            const auto found = names.find(rel.substr(pos));
            if (found == names.end()) continue;
            const std::string folder = pos ? rel.substr(0, pos - 1) : std::string();
            if (!folder.empty() && !safe_rel(folder)) continue;
            hits[folder].insert(found->first);
            break;
        }
    }
    if (hits.empty()) return false;
    size_t most = 0;
    for (const auto& [folder, found] : hits) most = std::max(most, found.size());
    std::vector<std::string> best, named;
    for (const auto& [folder, found] : hits) {
        if (found.size() != most) continue;
        best.push_back(folder);
        for (const auto& part : fs::path(folder)) {
            if (part == std::to_string(steam_id) || part == std::to_string(static_cast<uint32_t>(steam_id))) {
                named.push_back(folder);
                break;
            }
        }
    }
    if (best.size() > 1 && named.size() != 1) {
        MLR_LOGW(kTag, "Steam Cloud: %zu folders of the home have the names of the cloud's files alike (~/%s, ~/%s): none is taken",
                 best.size(), best[0].c_str(), best[1].c_str());
        return false;
    }
    root = best.size() > 1 ? named.front() : best.front();
    return true;
}

// Sets s.maps from the game's rules, or from Remote Storage's names when the game has no rules (UFS), and lists the
// cloud's files into `cloud`. kNoPlace: the game's saves have no place in the home on this launch; kNoAnswer: Steam did not
// list them, and the end of the game asks again.
enum class Prepared { kReady, kNoPlace, kNoAnswer };
Prepared prepare_listing(Session& s, Client& steam, const Kv& ufs, Listing& cloud) {
    s.maps = mac_mappings(ufs, steam.account(), s.home, app_bundle_id());
    if (!s.maps.empty()) return list_cloud(steam, s.appid, s.maps, cloud) ? Prepared::kReady : Prepared::kNoAnswer;
    if (ufs.get("savefiles")) {
        MLR_LOGI(kTag, "Steam Cloud: the game's rules place no file in the Mac home: saves not synced");
        return Prepared::kNoPlace;
    }
    // No Auto-Cloud rules: pass-through first, just to read the names and find the folder they live in.
    s.maps = {Mapping{"", "", "*", true, kAllPlatforms}};
    if (!list_cloud(steam, s.appid, s.maps, cloud, true)) {
        s.maps.clear();
        return Prepared::kNoAnswer;
    }
    const std::string account = "Steam/userdata/" + std::to_string(steam.account());
    const char* steam_home = std::getenv("MACHLATOR_STEAM_HOME");
    std::string root;
    if (!find_name_root(s.home, cloud.files, s.owner, root)) {
        // The names are the game's own, not paths of its saves (Divinity: Original Sin: _SAVE_<profile>/Savegames_patch/...),
        // or it has not run here yet. It reads those files through ISteamRemoteStorage: the client has to have them.
        if (!steam_home || !*steam_home || !exists_folded(steam_home, account)) {
            s.maps.clear();
            MLR_LOGI(kTag, "Steam Cloud: the game has no save rules, and no folder is known for its %zu cloud file(s): saves not "
                     "synced", cloud.files.size());
            return Prepared::kNoPlace;
        }
        s.home = resolve(steam_home, account + "/" + std::to_string(s.appid) + "/remote");
        s.ufs = s.direct = true;
        MLR_LOGI(kTag, "Steam Cloud: the game has no save rules, and no folder of the home has its %zu cloud file(s): synced with the "
                 "Steam client's own Remote Storage, where the game reads them (%d there now)", cloud.files.size(),
                 steam.storage_count());
        return Prepared::kReady;
    }
    s.maps[0].mac = root;
    s.ufs = true;
    for (const auto& [key, i] : cloud.at) s.cloud_names.insert(key);
    MLR_LOGI(kTag, "Steam Cloud: the game has no save rules; its Remote Storage files are in ~/%s: synced there",
             root.c_str());
    // Valve's Android client keeps the game's ISteamRemoteStorage files in its own home (the Steam host's): the game
    // reads and writes those as "Steam Cloud" and copies them into the home on start. They have to change with the
    // cloud's, or the game puts its old copy back over the downloaded one.
    // Always this account's and this game's folder: another game may have files of the same names in its own.
    const std::string own = account + "/" + std::to_string(s.appid) + "/remote";
    std::error_code ec;
    if (steam_home && *steam_home && fs::is_directory(resolve(steam_home, own), ec)) s.mirror = resolve(steam_home, own);
    MLR_LOGI(kTag, "Steam Cloud: Valve's Remote Storage copy of them in the Steam client's home: %s",
             s.mirror.empty() ? "none yet, only the home's files are synced" : "kept the same");
    return Prepared::kReady;
}

void sync_before(Session& s) {
    Kv ufs;
    if (!read_rules(s.data_dir, ufs, 30)) return;
    bool refresh_host = false;
    {
        Client steam;
        if (!steam.connect(20)) {
            if (steam.off()) s.upload = false;
            return;
        }
        s.owner = steam.steam_id();
        Listing cloud;
        if (const Prepared p = prepare_listing(s, steam, ufs, cloud); p != Prepared::kReady) {
            if (p == Prepared::kNoPlace) s.upload = false;
            return;
        }
        State state = load_state(s.data_dir, s.owner, s.place());
        if (s.ufs && !state.base.empty()) {
            // A state older than a sync that went on elsewhere (or from a test build) names neither side: start fresh.
            int64_t newest = 0;
            const std::vector<Local> local = list_local(s, &cloud, newest);
            bool known = false;
            for (const auto& kv : state.base) {
                const Remote* c = cloud.find(kv.first);
                if (c && c->sha == kv.second) { known = true; break; }
                for (const Local& l : local) {
                    if (l.key == kv.first && l.sha == kv.second) { known = true; break; }
                }
                if (known) break;
            }
            if (!known) {
                state = State{};
                state.owner = s.owner;
                MLR_LOGI(kTag, "Steam Cloud: the old sync state matches neither side: starting fresh");
            }
        }
        std::set<std::string> kept;
        download(s, steam, cloud, state, kept);
        save_state(s.data_dir, state, s.place());
        if (s.direct) MLR_LOGI(kTag, "Steam Cloud: the Steam client lists %d file(s) for the game", steam.storage_count());
        refresh_host = s.mirror_changed;
        if (s.upload) {
            g_stop = false;
            g_at_start = true;
            upload(s, steam, cloud, state, kept, false);
            g_at_start = false;
            g_stop = false;
            save_state(s.data_dir, state, s.place());
        }
    }
    if (refresh_host) {
        // Valve's client holds its Remote Storage file list in memory from its own start: a fresh host reads the files
        // written above. Without that, the game goes on comparing with the old copies and puts them back in the home.
        if (refresh_steam_host()) {
            MLR_LOGI(kTag, "Steam Cloud: Steam client restarted to take the new Remote Storage copy");
        } else {
            // The game may go on from the older files, and they must not go up over the newer ones.
            s.upload = false;
            MLR_LOGW(kTag, "Steam Cloud: the Steam client was not restarted after its Remote Storage copy changed: the game may "
                     "keep its older files, nothing is uploaded after it");
        }
    }
}

void sync_after(Session& s) {
    Kv ufs;
    if (s.maps.empty()) {
        if (!read_rules(s.data_dir, ufs, 0)) return;
    } else {
        // A save written as the game ended is left a second to be whole. Nothing changed here: Steam is not asked.
        const State state = load_state(s.data_dir, s.owner, s.place());
        std::vector<Local> local;
        for (int i = 0; i < 5; ++i) {
            int64_t newest = 0;
            local = list_local(s, nullptr, newest);
            struct timespec now {};
            ::clock_gettime(CLOCK_REALTIME, &now);
            const int64_t age = int64_t{now.tv_sec} * 1000000000 + now.tv_nsec - newest;
            if (age < 0 || age >= 1000000000) break;
            std::this_thread::sleep_for(std::chrono::nanoseconds(1000000000 - age));
        }
        if (std::none_of(local.begin(), local.end(), [&](const Local& l) {
                const auto b = state.base.find(l.key);
                return b == state.base.end() || b->second != l.sha;
            })) {
            MLR_LOGI(kTag, "Steam Cloud upload: the game changed none of its %zu file(s)", local.size());
            return;
        }
    }
    tell_upload(true, 0, 0);
    Client steam;
    if (!steam.connect(6)) return;
    Listing cloud;
    if (s.maps.empty()) {
        s.owner = steam.steam_id();
        if (prepare_listing(s, steam, ufs, cloud) != Prepared::kReady) return;
    } else {
        if (steam.steam_id() != s.owner) {
            MLR_LOGW(kTag, "Steam Cloud upload: another account is signed in now: nothing uploaded");
            return;
        }
        if (!list_cloud(steam, s.appid, s.maps, cloud, s.ufs)) return;
    }
    State state = load_state(s.data_dir, s.owner, s.place());
    upload(s, steam, cloud, state, {}, true);
    save_state(s.data_dir, state, s.place());
}

}  // namespace

void set_cloud_choice_sink(CloudChoiceSink sink) { g_choice_sink.store(sink); }
void set_cloud_upload_sink(CloudUploadSink sink) { g_upload_sink.store(sink); }
void set_cloud_host_refresh_sink(CloudHostRefreshSink sink) { g_host_refresh_sink.store(sink); }

void steam_cloud_before_start(const std::string& data_dir) {
    const char* mode = std::getenv("MACHLATOR_CLOUD_SAVES");
    if (!mode || !*mode) return;
    if (std::strcmp(mode, "off") == 0) {
        MLR_LOGI(kTag, "Steam Cloud: the sync of the game's saves is switched off (the launcher's Steam settings, or MACHLATOR_CLOUD_SAVES=off "
                 "among the game's variables)");
        return;
    }
    if (std::strcmp(mode, "sync") != 0 && std::strcmp(mode, "download") != 0) {
        MLR_LOGW(kTag, "MACHLATOR_CLOUD_SAVES=%s is not known here (sync, download, off): not used", mode);
        return;
    }
    if (!steam_bridge_enabled()) {
        MLR_LOGI(kTag, "Steam Cloud: the game starts without Steam: saves not synced");
        return;
    }
    const char* app_env = std::getenv("SteamAppId");
    const char* home_env = std::getenv("HOME");
    const uint32_t appid = app_env ? static_cast<uint32_t>(std::strtoul(app_env, nullptr, 10)) : 0;
    if (!appid || !home_env || !*home_env) {
        MLR_LOGW(kTag, "Steam Cloud: no app id or home: saves not synced");
        return;
    }
    const char* up = std::getenv("MACHLATOR_CLOUD_UPLOAD");
    const bool upload_off = up && std::strcmp(up, "0") == 0;
    if (upload_off) MLR_LOGI(kTag, "Steam Cloud: the upload is switched off (MACHLATOR_CLOUD_UPLOAD=0): download only");
    std::lock_guard lock(sync_mutex());
    Session& s = session();
    s.data_dir = data_dir;
    s.home = home_env;
    s.appid = appid;
    s.upload = std::strcmp(mode, "sync") == 0 && !upload_off;
    sync_before(s);
}

void steam_cloud_after_game() {
    std::lock_guard lock(sync_mutex());  // a second caller leaves when the first one's upload is over
    static bool done = false;
    Session& s = session();
    if (done || !s.upload) return;
    done = true;
    g_stop = false;
    g_at_end = true;
    sync_after(s);
    g_at_end = false;
}

bool steam_cloud_uploading_after_game() { return g_at_end.load(); }

void steam_cloud_stop_upload() {
    if (!g_at_start.load() && !g_at_end.load()) return;
    MLR_LOGI(kTag, "Steam Cloud upload: the player does not wait for it");
    g_stop = true;
}

}  // namespace machlator::frameworks

#endif  // __ANDROID__
