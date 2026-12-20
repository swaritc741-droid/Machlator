// Two-way sync of the game's Steam Auto-Cloud files with the cloud, where the game's Steam Cloud rules place them on
// macOS. Steam's Linux client cannot do it for a Mac game run through a compatibility tool: it has no Mac folders, so
// it skips every rule with a macOS root override ("ResolvePath failed"), at launch and at exit. The game's process does
// it instead, through the signed-in Steam client's own service calls (ISteamUnifiedMessages: Cloud.EnumerateUserFiles,
// the upload batch calls) and its HTTP client (ISteamHTTP: the files' downloads and uploads), as the Steam client does
// for its own sync. Online only; offline, saves stay here and are synced at the next online start.
//
// For each file, three hashes decide: here (L), in the cloud (C), and the one both sides last had (B, the base, kept in
// cloud.autocloud). The side that changed since B wins; a file changed on both sides (or made on both without a base)
// is a conflict: at start the cloud's copy replaces it and this one is kept in windows-cloud-conflicts/ (or, with
// MACHLATOR_SYNC_RESOLVE=local, this one is uploaded and the cloud's kept there), at exit it is left for the next
// start. A file deleted on one side stays where it is on the other: nothing is deleted in the cloud.

#include "host_cloud.hpp"
#include "host_cloud_internal.hpp"

#include <dlfcn.h>
#include <strings.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace machlator::linux_host {
namespace cloud_detail {
namespace {

constexpr const char* kState = "cloud.autocloud";
constexpr const char* kStaging = "windows-cloud-staging";
constexpr const char* kConflicts = "windows-cloud-conflicts";
constexpr uint64_t kMaxFile = 1ull << 30;
constexpr int kStallSeconds = 60;  // a transfer with no byte moving for this long fails (Steam's HTTP client)

int64_t now_ns() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}
constexpr int64_t kSecond = 1000000000;
std::atomic<int64_t> g_quit_ns{0};  // when Steam's Stop came; 0 before
// What a sync may take after Steam's Stop: the process ends 10 s after it (host_main.cpp), and a second is left for
// the exit. No limit before.
int64_t quit_limit() {
    const int64_t quit = g_quit_ns.load();
    return quit ? quit + 9 * kSecond : INT64_MAX;
}

// MACHLATOR_SYNC_RESOLVE from the launch options: which copy a file changed on both sides keeps, "remote" (the
// cloud's, also when unset) or "local" (this device's). The other copy is kept in windows-cloud-conflicts/.
bool keep_local() {
    static const bool local = [] {
        const char* v = std::getenv("MACHLATOR_SYNC_RESOLVE");
        if (!v || !*v || std::strcmp(v, "remote") == 0) return false;
        if (std::strcmp(v, "local") == 0) return true;
        say("MACHLATOR_SYNC_RESOLVE=%s is not known (local, remote): the cloud's copy is taken", v);
        return false;
    }();
    return local;
}

std::string fold(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}
bool folded_equal(const std::string& a, const std::string& b) { return fold(a) == fold(b); }

// --- SHA-1 (the cloud names files' contents by it) -------------------------------------------------------------------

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
    std::array<uint8_t, 20> done() {
        const uint64_t bits = bytes_ * 8;
        const uint8_t one = 0x80, zero = 0;
        add(&one, 1);
        while (used_ != 56) add(&zero, 1);
        for (int i = 7; i >= 0; --i) {
            const auto b = static_cast<uint8_t>(bits >> (i * 8));
            add(&b, 1);
        }
        std::array<uint8_t, 20> out{};
        for (int i = 0; i < 20; ++i) out[i] = static_cast<uint8_t>(h_[i / 4] >> (24 - (i % 4) * 8));
        return out;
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

std::string hex(const std::array<uint8_t, 20>& d) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    for (uint8_t b : d) {
        s += digits[b >> 4];
        s += digits[b & 15];
    }
    return s;
}
std::string sha1_hex(const std::string& data) {
    Sha1 s;
    s.add(reinterpret_cast<const uint8_t*>(data.data()), data.size());
    return hex(s.done());
}

// A file of the home read whole, or false (with `ec`'s message in `why`).
bool read_whole(const fs::path& p, std::string& out, std::string& why) {
    std::error_code ec;
    const uint64_t size = fs::file_size(p, ec);
    if (ec || size > kMaxFile) {
        why = ec ? ec.message() : "larger than 1 GiB";
        return false;
    }
    std::ifstream f(p, std::ios::binary);
    out.resize(size);
    if (!f.read(out.data(), static_cast<std::streamsize>(size)) || f.peek() != std::ifstream::traits_type::eof()) {
        why = "read error, or the file changed while it was read";
        return false;
    }
    return true;
}

// --- protocol buffers, as far as the Cloud service's messages need them ----------------------------------------------

struct Pb {
    std::string b;
    void varint(uint64_t v) {
        do {
            b += static_cast<char>((v & 0x7f) | (v > 0x7f ? 0x80 : 0));
            v >>= 7;
        } while (v);
    }
    Pb& num(int field, uint64_t v) {
        varint(static_cast<uint64_t>(field) << 3);
        varint(v);
        return *this;
    }
    Pb& str(int field, const std::string& v) {
        varint(static_cast<uint64_t>(field) << 3 | 2);
        varint(v.size());
        b += v;
        return *this;
    }
};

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
    const std::vector<std::string>& all(int f) const {
        static const std::vector<std::string> none;
        const auto it = strs.find(f);
        return it == strs.end() ? none : it->second;
    }
    bool has(int f) const { return strs.count(f) || nums.count(f); }
};

bool decode(const std::string& in, Fields& out) {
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
            std::memcpy(&v, in.data() + i, n);  // little endian
            i += n;
            out.nums[field].push_back(v);
            break;
        }
        case 2:
            if (!varint(v) || in.size() - i < v) return false;
            out.strs[field].push_back(in.substr(i, v));
            i += v;
            break;
        default:
            return false;
        }
    }
    return true;
}

// --- the signed-in Steam client --------------------------------------------------------------------------------------
// ISteamClient017: 0 CreateSteamPipe, 1 BReleaseSteamPipe, 2 ConnectToGlobalUser,
// 4 ReleaseUser, 5 GetISteamUser, 12 GetISteamGenericInterface, 17 GetISteamRemoteStorage. ISteamUser021:
// 2 GetSteamID. ISteamRemoteStorage016: 20 GetQuota, 21 IsCloudEnabledForAccount, 22 IsCloudEnabledForApp.
// ISteamUnifiedMessages001: 0 SendMethod, 1 GetMethodResponseInfo, 2 GetMethodResponseData, 3 ReleaseMethod.
// ISteamHTTP003: 0 CreateHTTPRequest, 2 SetHTTPRequestNetworkActivityTimeout, 3 SetHTTPRequestHeaderValue,
// 5 SendHTTPRequest, 11 GetHTTPResponseBodySize, 12 GetHTTPResponseBodyData, 14 ReleaseHTTPRequest,
// 16 SetHTTPRequestRawPostBody. Call results through the pipe (Steam_GetAPICallResult), whose callbacks are pumped.

using Header = std::pair<std::string, std::string>;

class Service {
public:
    ~Service() {
        if (!client_) return;
        if (user_) fn<void, int32_t, int32_t>(client_, 4)(client_, pipe_, user_);
        if (pipe_) fn<bool, int32_t>(client_, 1)(client_, pipe_);
    }

    // False, logged, without a signed-in client with Steam Cloud on for the account and the game (offline: off).
    bool connect() {
        const char* lib = std::getenv("MACHLATOR_STEAM_LIBDIR");
        if (!lib || !*lib) return false;
        void* h = dlopen((std::string(lib) + "/steamclient.so").c_str(), RTLD_NOW | RTLD_GLOBAL);
        auto create = h ? reinterpret_cast<void* (*)(const char*, int*)>(dlsym(h, "CreateInterface")) : nullptr;
        get_result_ = h ? reinterpret_cast<bool (*)(int32_t, uint64_t, void*, int, int, bool*)>(
                              dlsym(h, "Steam_GetAPICallResult"))
                        : nullptr;
        next_callback_ = h ? reinterpret_cast<bool (*)(int32_t, void*)>(dlsym(h, "Steam_BGetCallback")) : nullptr;
        free_callback_ = h ? reinterpret_cast<bool (*)(int32_t)>(dlsym(h, "Steam_FreeLastCallback")) : nullptr;
        int rc = 0;
        client_ = create && get_result_ && next_callback_ && free_callback_ ? create("SteamClient017", &rc) : nullptr;
        if (!client_) {
            say("no Steam client: Steam Cloud saves not synced");
            return false;
        }
        pipe_ = fn<int32_t>(client_, 0)(client_);
        user_ = pipe_ ? fn<int32_t, int32_t>(client_, 2)(client_, pipe_) : 0;
        auto generic = [&](const char* version) {
            return fn<void*, int32_t, int32_t, const char*>(client_, 12)(client_, user_, pipe_, version);
        };
        if (user_) {
            rs_ = fn<void*, int32_t, int32_t, const char*>(client_, 17)(client_, user_, pipe_,
                                                                       "STEAMREMOTESTORAGE_INTERFACE_VERSION016");
            void* su = fn<void*, int32_t, int32_t, const char*>(client_, 5)(client_, user_, pipe_, "SteamUser021");
            steam_id_ = su ? fn<uint64_t>(su, 2)(su) : 0;
            um_ = generic("STEAMUNIFIEDMESSAGES_INTERFACE_VERSION001");
            http_ = generic("STEAMHTTP_INTERFACE_VERSION003");
        }
        if (!rs_ || !um_ || !http_ || (steam_id_ >> 52) != 0x011) {  // an individual account of the public universe
            say("the Steam client has no signed-in user: Steam Cloud saves not synced");
            return false;
        }
        if (!fn<bool>(rs_, 21)(rs_) || !fn<bool>(rs_, 22)(rs_)) {
            say("Steam Cloud is off for this account or game (or Steam is offline): saves stay here and are synced at "
                "the next start with Steam Cloud on");
            return false;
        }
        return true;
    }
    uint64_t steam_id() const { return steam_id_; }
    uint32_t account() const { return static_cast<uint32_t>(steam_id_); }
    // What the game's cloud has free; false when unknown.
    bool available(uint64_t& free) {
        uint64_t total = 0;
        return fn<bool, uint64_t*, uint64_t*>(rs_, 20)(rs_, &total, &free) && total > 0 && free <= total;
    }

    // A Cloud service method: its EResult (1: OK, with the answer in `out`; 0: no answer by `deadline`).
    int call(const char* method, const Pb& body, Fields& out, int64_t deadline) {
        const uint64_t h = fn<uint64_t, const char*, const void*, uint32_t, uint64_t>(um_, 0)(
            um_, method, body.b.data(), static_cast<uint32_t>(body.b.size()), ++context_);
        if (!h) return 0;
        uint32_t size = 0;
        int32_t result = 0;
        while (!fn<bool, uint64_t, uint32_t*, int32_t*>(um_, 1)(um_, h, &size, &result)) {
            if (!wait(deadline)) {
                fn<bool, uint64_t>(um_, 3)(um_, h);
                say("%s: no answer from Steam", method);
                return 0;
            }
        }
        std::string data(size, '\0');
        fn<bool, uint64_t, void*, uint32_t, bool>(um_, 2)(um_, h, data.data(), size, true);
        if (result == 1 && !decode(data, out)) {
            say("%s: the answer could not be read", method);
            return 0;
        }
        return result;
    }

    // An HTTP request through Steam: true with the status and body when it was answered by `deadline`. It fails by
    // itself after kStallSeconds without a byte moving.
    bool http(int method, const std::string& url, const std::vector<Header>& headers, const std::string* body,
              int& status, std::string& out, int64_t deadline) {
        const uint32_t h = fn<uint32_t, int, const char*>(http_, 0)(http_, method, url.c_str());
        if (!h) return false;
        fn<bool, uint32_t, uint32_t>(http_, 2)(http_, h, kStallSeconds);
        std::string type = "application/octet-stream";
        for (const Header& kv : headers) {
            if (strcasecmp(kv.first.c_str(), "Content-Type") == 0) {
                type = kv.second;
            } else {
                fn<bool, uint32_t, const char*, const char*>(http_, 3)(http_, h, kv.first.c_str(), kv.second.c_str());
            }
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
        while (answered && !get_result_(pipe_, call, done, sizeof(done), 2101, &failed)) {
            answered = wait(deadline);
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

private:
    template <typename R, typename... A>
    static R (*fn(void* obj, int slot))(void*, A...) {
        return reinterpret_cast<R (*)(void*, A...)>((*static_cast<void***>(obj))[slot]);
    }
    // The pipe's callbacks taken (none is for this code), then a short sleep; false once `deadline` passed.
    bool wait(int64_t deadline) {
        alignas(8) uint8_t msg[32];  // CallbackMsg_t
        while (next_callback_(pipe_, msg)) free_callback_(pipe_);
        if (now_ns() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return true;
    }
    void* client_ = nullptr;
    void *rs_ = nullptr, *um_ = nullptr, *http_ = nullptr;
    int32_t pipe_ = 0, user_ = 0;
    uint64_t steam_id_ = 0, context_ = 0;
    bool (*get_result_)(int32_t, uint64_t, void*, int, int, bool*) = nullptr;
    bool (*next_callback_)(int32_t, void*) = nullptr;
    bool (*free_callback_)(int32_t) = nullptr;
};

constexpr int kGet = 1, kPut = 4;

// --- what is synced: the rules' folders, each as the cloud names it and where it is in the home ----------------------

struct Mapping {
    std::string prefix;  // "%<root>%<from>/" as the rule spells it
    std::string mac;     // its folder in the home ("" for the home itself)
    std::string pattern;
    bool recursive;
    uint32_t platforms;
};

// Whether two name patterns cannot both match a file name: their literal starts, or their literal ends, differ.
bool disjoint(const std::string& a, const std::string& b) {
    const std::string x = fold(a), y = fold(b);
    const auto head = [](const std::string& p) { return p.substr(0, p.find_first_of("*?[")); };
    const auto tail = [](const std::string& p) {
        const size_t w = p.find_last_of("*?]");
        return w == std::string::npos ? p : p.substr(w + 1);
    };
    const auto starts = [](const std::string& s, const std::string& p) { return s.compare(0, p.size(), p) == 0; };
    const auto ends = [](const std::string& s, const std::string& p) {
        return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
    };
    const std::string hx = head(x), hy = head(y), tx = tail(x), ty = tail(y);
    return (!starts(hx, hy) && !starts(hy, hx)) || (!ends(tx, ty) && !ends(ty, tx));
}

// Whether two folders' files can be the same: the same folder, or one inside a recursive one, with patterns that
// are not disjoint. Folders as prefixes of their files' names: "" (the top), or ending in "/" or "%".
bool overlap(const std::string& a, bool a_rec, const std::string& b, bool b_rec, const std::string& pa,
             const std::string& pb) {
    const std::string x = fold(a), y = fold(b);
    const bool nested = x == y || (a_rec && y.compare(0, x.size(), x) == 0) || (b_rec && x.compare(0, y.size(), y) == 0);
    return nested && !disjoint(pa, pb);
}

std::vector<Mapping> mappings(const std::vector<CloudRule>& rules) {
    std::vector<Mapping> out;
    for (const CloudRule& r : rules) {
        Mapping m{"%" + r.root + "%" + (r.from.empty() ? "" : r.from + "/"), r.mac, r.pattern, r.recursive, r.platforms};
        const auto folder = [](const std::string& mac) { return mac.empty() ? mac : mac + "/"; };
        const auto clash = std::find_if(out.begin(), out.end(), [&](const Mapping& o) {
            return overlap(m.prefix, m.recursive, o.prefix, o.recursive, m.pattern, o.pattern) ||
                   overlap(folder(m.mac), m.recursive, folder(o.mac), o.recursive, m.pattern, o.pattern);
        });
        if (clash != out.end()) {
            say("the Steam Cloud rule for %s%s shares files with the one for %s%s: left out", m.prefix.c_str(),
                m.pattern.c_str(), clash->prefix.c_str(), clash->pattern.c_str());
            continue;
        }
        out.push_back(std::move(m));
    }
    return out;
}

// A path below a rule's folder that a cloud name may hold: relative, without "." or "..", no control characters.
bool safe_tail(const std::string& tail) {
    return safe_rel(tail) && tail.back() != '/' &&
           std::none_of(tail.begin(), tail.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20; });
}

bool matches(const Mapping& m, const std::string& tail) {
    if (!m.recursive && tail.find('/') != std::string::npos) return false;
    const std::string name = tail.substr(tail.rfind('/') + 1);
    return fnmatch(m.pattern.c_str(), name.c_str(), FNM_CASEFOLD | FNM_NOESCAPE) == 0;
}

struct Local {
    const Mapping* map;
    fs::path path;
    std::string tail, sha;
};
struct Remote {
    const Mapping* map;
    std::string name, tail, sha, url;
    uint64_t size, time;
    uint32_t platforms;
};

uint32_t platform_mask(const std::vector<std::string>& names) {
    uint32_t mask = 0;
    for (const std::string& n : names) {
        if (folded_equal(n, "windows")) mask |= 1;
        else if (folded_equal(n, "macos")) mask |= 2;
        else if (folded_equal(n, "linux")) mask |= 4;
        else mask = kAllPlatforms;  // "All", or a name this code does not know: kept as every system
    }
    return mask ? mask : kAllPlatforms;
}

// --- the state: the account whose saves these are, and each file's base ----------------------------------------------

// A base is "seeded" for a file that was only here at the first sync: never in the cloud, so it decides only while
// the cloud has no file of the name (cases 7 and 8 in Sync::run); one the cloud gets meanwhile is compared without a
// base (case 12).
struct State {
    uint64_t owner = 0;
    std::map<std::string, std::string> base;  // folded cloud name -> sha1
    std::set<std::string> seeded;
    void set(const std::string& key, const std::string& sha) {
        base[key] = sha;
        seeded.erase(key);
    }
    void drop(const std::string& key) {
        base.erase(key);
        seeded.erase(key);
    }
};

// Lines: "b <sha1> <name>", or "s" for a seeded base.
bool load_state(const std::string& path, State& st) {
    std::ifstream f(path);
    std::string line;
    if (!std::getline(f, line) || line != "machlator-autocloud 1") return false;
    if (!std::getline(f, line) || line.rfind("owner ", 0) != 0) return false;
    st.owner = std::strtoull(line.c_str() + 6, nullptr, 10);
    while (std::getline(f, line)) {
        if (line.size() < 44 || (line[0] != 'b' && line[0] != 's') || line[1] != ' ' || line[42] != ' ') return false;
        st.base[line.substr(43)] = line.substr(2, 40);
        if (line[0] == 's') st.seeded.insert(line.substr(43));
    }
    return st.owner != 0;
}

bool save_state(const std::string& path, const State& st) {
    std::string s = "machlator-autocloud 1\nowner " + std::to_string(st.owner) + "\n";
    for (const auto& [key, sha] : st.base) s += (st.seeded.count(key) ? "s " : "b ") + sha + " " + key + "\n";
    return write_file(path, std::vector<uint8_t>(s.begin(), s.end()));
}

// --- one sync --------------------------------------------------------------------------------------------------------

enum class When { kEnter, kStart, kExit };

class Sync {
public:
    Sync(std::string data_dir, uint32_t appid, When when)
        : data_(std::move(data_dir)), home_(fs::path(data_) / "home"), appid_(appid), when_(when) {}

    // Signed in, rules read, both sides listed: false (logged) when any of it could not be had in full.
    bool prepare(const fs::path& client) {
        if (!svc_.connect()) return false;
        std::vector<CloudRule> rules;
        if (!cloud_rules(client, appid_, std::to_string(svc_.account()), rules) || rules.empty()) {
            say("the game has no Steam Cloud rules for macOS: nothing synced");
            return false;
        }
        maps_ = mappings(rules);
        return list_cloud() && list_home();
    }
    uint64_t owner() const { return svc_.steam_id(); }
    // At the first sync, the saves of the game's Windows build that Steam set aside on this device for this account
    // (when the game moved from Proton to this tool: a session played offline, or with Steam Cloud off, never reached
    // the cloud) go into the home where it has no file of the name. They count as made here: one the cloud lacks goes
    // up, one that differs from the cloud's is a conflict. A copy that failed is logged and left where Steam keeps it.
    // False (logged) when the home could not be listed again after the copies.
    bool take_windows_saves(const fs::path& client) {
        const std::string app = std::to_string(appid_), account = std::to_string(svc_.account());
        // The account's own folder, else the one Steam uses without an account at hand (account_of).
        fs::path user = client / "userdata" / account;
        if (!has_files(user / app / "ac")) {
            user = client / "userdata" / "0";
            if (!has_files(user / app / "ac") || account_of(client, user) != account) return true;
        }
        bool failed = false;
        if (!import_by_cloud_rules(home_, client, app, user, Take::kNew, failed)) return true;
        if (failed) {
            say("some of the Windows build's saves could not be taken: they stay in %s", (user / app / "ac").c_str());
        }
        std::map<std::string, Local> before;
        before.swap(local_);
        if (!list_home()) return false;
        for (const auto& kv : local_) {
            if (!before.count(kv.first)) windows_.insert(kv.first);
        }
        return true;
    }
    // At the first sync, the other files only here get a base: they stay here, and go to the cloud once the game
    // changes them (another account's files are not uploaded as they are).
    void seed(State& st) const {
        for (const auto& [key, l] : local_) {
            if (!cloud_.count(key) && !st.base.count(key) && !windows_.count(key)) {
                st.base[key] = l.sha;
                st.seeded.insert(key);
            }
        }
    }
    void log_unmapped() const;
    void run(State& st);

private:
    bool list_cloud();
    bool list_home();
    // `seconds` from now, or sooner after Steam's Stop (quit_limit).
    static int64_t deadline(int64_t seconds) { return std::min(now_ns() + seconds * kSecond, quit_limit()); }
    bool download(const std::vector<std::string>& keys, std::map<std::string, fs::path>& staged);
    void upload(const std::vector<std::string>& keys, State& st);
    bool keep_conflict(const Local& l, std::string& kept);
    bool keep_cloud_copy(const std::string& key);

    std::string data_;
    fs::path home_;
    uint32_t appid_;
    When when_;
    Service svc_;
    std::vector<Mapping> maps_;
    std::map<std::string, Remote> cloud_;
    std::map<std::string, Local> local_;
    std::set<std::string> windows_;  // taken from the Windows build's saves at the first sync
    size_t done_down_ = 0, done_up_ = 0, conflicts_ = 0, left_ = 0;
};

bool Sync::list_cloud() {
    uint64_t total = 0, seen = 0;
    for (;;) {
        Fields out;
        const int r = svc_.call("Cloud.EnumerateUserFiles#1", Pb().num(1, appid_).num(2, 1).num(3, 500).num(4, seen),
                                out, deadline(60));
        if (r != 1) {
            say("the game's Steam Cloud files could not be listed (EResult %d): nothing synced", r);
            return false;
        }
        total = out.num(2);
        const auto& files = out.all(1);
        for (const std::string& raw : files) {
            Fields f;
            if (!decode(raw, f)) {
                say("a listing of the game's Steam Cloud files could not be read: nothing synced");
                return false;
            }
            Remote c{nullptr, f.str(3), "", fold(f.str(10)), f.str(6), f.num(5), f.num(4), platform_mask(f.all(9))};
            for (const Mapping& m : maps_) {
                if (c.name.size() <= m.prefix.size() || !folded_equal(c.name.substr(0, m.prefix.size()), m.prefix)) {
                    continue;
                }
                const std::string tail = c.name.substr(m.prefix.size());
                if (!matches(m, tail)) continue;
                if (!safe_tail(tail) || c.sha.size() != 40) {
                    say("the Steam Cloud file %s cannot be placed in the home: nothing synced", c.name.c_str());
                    return false;
                }
                c.map = &m;
                c.tail = tail;
                break;
            }
            if (c.map && !cloud_.emplace(fold(c.name), c).second) {
                say("the Steam Cloud lists %s twice: nothing synced", c.name.c_str());
                return false;
            }
        }
        seen += files.size();
        if (files.empty() || seen >= total) break;
    }
    if (seen != total) {
        say("the game's Steam Cloud listing ended early (%llu of %llu files): nothing synced",
            static_cast<unsigned long long>(seen), static_cast<unsigned long long>(total));
        return false;
    }
    return true;
}

bool Sync::list_home() {
    for (const Mapping& m : maps_) {
        const fs::path dir = resolve(home_, m.mac);
        std::error_code ec;
        fs::path at = dir;
        for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator();
             it.increment(ec)) {
            if (!m.recursive) it.disable_recursion_pending();
            at = it->path();
            const fs::file_status st = it->symlink_status(ec);
            if (ec) break;
            if (!fs::is_regular_file(st)) continue;
            const std::string tail = at.lexically_relative(dir).generic_string();
            if (tail.size() > 14 && tail.compare(tail.size() - 14, 14, ".mlrcloud-part") == 0) continue;
            if (!matches(m, tail)) continue;
            std::string data, why;
            if (!safe_tail(tail) || !read_whole(at, data, why)) {
                say("%s could not be read (%s): nothing synced", at.c_str(), why.empty() ? "its name" : why.c_str());
                return false;
            }
            if (!local_.emplace(fold(m.prefix + tail), Local{&m, at, tail, sha1_hex(data)}).second) {
                say("%s has a twin whose name differs only in case: nothing synced", at.c_str());
                return false;
            }
        }
        if (unreadable(ec)) {
            say("%s could not be listed (%s): nothing synced", at.c_str(), ec.message().c_str());
            return false;
        }
    }
    return true;
}

// The home's files no rule takes: kept on this device only.
void Sync::log_unmapped() const {
    std::set<fs::path> mapped;
    for (const auto& [key, l] : local_) mapped.insert(l.path);
    size_t n = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(home_, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code e2;
        const std::string rel = it->path().lexically_relative(home_).generic_string();
        if (it->is_directory(e2) && (rel == "Library/Caches" || rel == "Library/Logs")) it.disable_recursion_pending();
        if (it->is_regular_file(e2) && !it->is_symlink(e2) && !mapped.count(it->path())) ++n;
    }
    if (n) say("%zu file(s) of the home are outside the game's Steam Cloud rules: kept on this device only", n);
}

// The cloud's copies of `keys` in the staging folder, checked against their hashes, with the cloud's times. False when
// one could not be had.
bool Sync::download(const std::vector<std::string>& keys, std::map<std::string, fs::path>& staged) {
    const fs::path dir = fs::path(data_) / kStaging;
    std::error_code ec;
    fs::create_directories(dir, ec);
    for (const std::string& key : keys) {
        const Remote& c = cloud_.at(key);
        std::string body;
        int status = 0;
        if (c.size > 0 && (!svc_.http(kGet, c.url, {}, nullptr, status, body, deadline(600 + int64_t(c.size >> 13))) ||
                           status != 200)) {
            say("%s could not be downloaded (HTTP %d)", c.name.c_str(), status);
            return false;
        }
        if (body.size() != c.size || sha1_hex(body) != c.sha) {
            say("%s arrived damaged: not taken", c.name.c_str());
            return false;
        }
        const fs::path p = dir / std::to_string(staged.size());
        if (!write_file(p.string(), std::vector<uint8_t>(body.begin(), body.end()))) {
            say("%s could not be written to %s", c.name.c_str(), dir.c_str());
            return false;
        }
        const struct timespec times[2] = {{static_cast<time_t>(c.time), 0}, {static_cast<time_t>(c.time), 0}};
        ::utimensat(AT_FDCWD, p.c_str(), times, 0);
        staged[key] = p;
    }
    return true;
}

// A conflict's copy here, kept before the cloud's replaces it: windows-cloud-conflicts/<its path in the home>.<hash>,
// once per content.
bool Sync::keep_conflict(const Local& l, std::string& kept) {
    const fs::path to = fs::path(data_) / kConflicts /
                        (l.path.lexically_relative(home_).generic_string() + "." + l.sha.substr(0, 12));
    kept = to.string();
    std::error_code ec;
    if (fs::exists(to, ec)) return true;
    fs::create_directories(to.parent_path(), ec);
    const fs::path part = to.string() + ".part";
    if (!ec) fs::copy_file(l.path, part, fs::copy_options::overwrite_existing, ec);
    if (!ec) fs::rename(part, to, ec);
    return !ec;
}

// The cloud's copy of a conflict, kept before this one replaces it (MACHLATOR_SYNC_RESOLVE=local), beside the
// copies keep_conflict keeps: windows-cloud-conflicts/<its path in the home>.<hash>.
bool Sync::keep_cloud_copy(const std::string& key) {
    std::map<std::string, fs::path> staged;
    if (!download({key}, staged)) return false;
    const Local& l = local_.at(key);
    const fs::path to = fs::path(data_) / kConflicts /
                        (l.path.lexically_relative(home_).generic_string() + "." + cloud_.at(key).sha.substr(0, 12));
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    if (!ec) fs::rename(staged.at(key), to, ec);
    if (ec) {
        say("the cloud's copy of %s could not be kept in %s (%s): left as it is", l.path.c_str(), to.c_str(),
            ec.message().c_str());
        return false;
    }
    say("%s changed here and in the cloud: this copy is uploaded, the cloud's kept as %s", l.path.c_str(), to.c_str());
    return true;
}

void Sync::upload(const std::vector<std::string>& keys, State& st) {
    char host[256] = "machlator";
    ::gethostname(host, sizeof(host) - 1);
    // One batch per folder of the cloud, as Steam uploads one rule's files.
    std::map<std::string, std::vector<std::string>> groups;
    for (const std::string& key : keys) groups[key.substr(0, key.rfind('/') + 1)].push_back(key);
    size_t waiting = keys.size();  // files of this group and the ones after it
    for (const auto& [group, members] : groups) {
        const size_t these = members.size();
        waiting -= these;
        struct Out {
            std::string key, name, data, sha;
            uint64_t time;
            uint32_t platforms;
        };
        std::vector<Out> outs;
        uint64_t bytes = 0, replaced = 0;
        for (const std::string& key : members) {
            const Local& l = local_.at(key);
            Out o;
            std::string why;
            if (!read_whole(l.path, o.data, why)) {
                say("%s could not be read (%s): not uploaded", l.path.c_str(), why.c_str());
                ++left_;
                continue;
            }
            const auto c = cloud_.find(key);
            o.key = key;
            o.name = c != cloud_.end() ? c->second.name : l.map->prefix + l.tail;
            o.sha = sha1_hex(o.data);
            struct stat sb {};
            o.time = static_cast<uint64_t>(::stat(l.path.c_str(), &sb) == 0 ? sb.st_mtime : std::time(nullptr));
            o.platforms = c != cloud_.end() ? c->second.platforms : l.map->platforms;
            bytes += o.data.size();
            if (c != cloud_.end()) replaced += c->second.size;
            outs.push_back(std::move(o));
        }
        if (outs.empty()) continue;
        if (uint64_t free = 0; svc_.available(free) && bytes > free + replaced) {
            say("the files of %s (%llu bytes) do not fit the game's Steam Cloud (%llu bytes free): not uploaded",
                group.c_str(), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(free));
            left_ += outs.size();
            continue;
        }
        // Not begun without the time for it after Steam's Stop: a batch left open blocks the game's uploads for a
        // minute, on every device.
        const int64_t need = (5 + static_cast<int64_t>(bytes >> 20)) * kSecond;
        if (now_ns() + need > quit_limit()) {
            say("no time left to upload %s: uploaded at the next sync", group.c_str());
            left_ += outs.size();
            continue;
        }
        Pb begin;
        begin.num(1, appid_).str(2, host);
        for (const Out& o : outs) begin.str(3, o.name);
        Fields b;
        const int r = svc_.call("Cloud.BeginAppUploadBatch#1", begin, b, deadline(60));
        if (r != 1) {
            // 108: another upload of the game's cloud is open (or was left open less than a minute ago).
            say("the upload of %s could not begin (EResult %d): uploaded at the next sync", group.c_str(), r);
            left_ += outs.size() + waiting;
            return;
        }
        const uint64_t batch = b.num(1);
        bool all = true;
        for (const Out& o : outs) {
            std::array<uint8_t, 20> raw{};
            for (size_t i = 0; i < 20; ++i) raw[i] = static_cast<uint8_t>(std::stoi(o.sha.substr(i * 2, 2), nullptr, 16));
            const std::string sha(raw.begin(), raw.end());
            Fields f;
            int rr = svc_.call("Cloud.ClientBeginFileUpload#1",
                               Pb().num(1, appid_).num(2, o.data.size()).num(3, o.data.size()).str(4, sha).num(5, o.time)
                                   .str(6, o.name).num(7, o.platforms).num(10, 0).num(13, batch),
                               f, deadline(60));
            if (rr != 1) {
                say("%s could not be uploaded (EResult %d)", o.name.c_str(), rr);
                all = false;
                ++left_;
                continue;
            }
            bool sent = !f.num(1);  // never encrypted
            if (!sent) say("%s: Steam asked for an encrypted upload, which this code does not make", o.name.c_str());
            for (const std::string& raw_block : sent ? f.all(2) : std::vector<std::string>()) {
                Fields blk;
                if (!decode(raw_block, blk)) {
                    sent = false;
                    break;
                }
                std::vector<Header> headers;
                for (const std::string& hr : blk.all(5)) {
                    Fields hf;
                    if (decode(hr, hf)) headers.emplace_back(hf.str(1), hf.str(2));
                }
                const uint64_t off = blk.num(6), len = blk.num(7, o.data.size());
                if (!blk.has(8) && (off > o.data.size() || len > o.data.size() - off)) {
                    sent = false;
                    break;
                }
                const std::string body = blk.has(8) ? blk.str(8) : o.data.substr(off, len);
                const std::string url = (blk.num(3, 1) ? "https://" : "http://") + blk.str(1) + blk.str(2);
                int status = 0;
                std::string reply;
                sent = svc_.http(static_cast<int>(blk.num(4, kPut)), url, headers, &body, status, reply,
                                 deadline(600 + static_cast<int64_t>(body.size() >> 13))) &&
                       status >= 200 && status < 300;
                if (!sent) {
                    say("%s could not be uploaded (HTTP %d)", o.name.c_str(), status);
                    break;
                }
            }
            // Committed and completed even after Steam's Stop: a batch left open blocks the game's uploads.
            Fields c;
            const int cr = svc_.call("Cloud.ClientCommitFileUpload#1",
                                     Pb().num(1, sent).num(2, appid_).str(3, sha).str(4, o.name), c,
                                     now_ns() + 60 * kSecond);
            if (sent && cr == 1 && c.num(1)) {
                st.set(o.key, o.sha);
                ++done_up_;
            } else {
                all = false;
                ++left_;  // at the next sync; the files after it are still sent
            }
        }
        Fields done;
        svc_.call("Cloud.CompleteAppUploadBatchBlocking#1", Pb().num(1, appid_).num(2, batch).num(3, all ? 1 : 2), done,
                  now_ns() + 60 * kSecond);
    }
}

void Sync::run(State& st) {
    std::vector<std::string> down, up, clash;
    std::set<std::string> keys;
    for (const auto& kv : local_) keys.insert(kv.first);
    for (const auto& kv : cloud_) keys.insert(kv.first);
    for (const auto& kv : st.base) keys.insert(kv.first);
    for (const std::string& key : keys) {
        const auto li = local_.find(key);
        const auto ci = cloud_.find(key);
        const auto bi = st.base.find(key);
        const Local* l = li == local_.end() ? nullptr : &li->second;
        const Remote* c = ci == cloud_.end() ? nullptr : &ci->second;
        // A seeded base was never the cloud's: against a file in the cloud there is none.
        const std::string* b = bi == st.base.end() || (c && st.seeded.count(key)) ? nullptr : &bi->second;
        if (l && c && l->sha == c->sha) {
            st.set(key, l->sha);  // 1: the same on both sides
        } else if (l && c) {
            if (b && l->sha == *b) down.push_back(key);       // 2: changed in the cloud
            else if (b && c->sha == *b) up.push_back(key);    // 3: changed here
            else clash.push_back(key);                         // 4, 12: changed on both sides, or made on both
        } else if (c) {
            if (!b || c->sha != *b) down.push_back(key);      // 6, 11: new or changed in the cloud
        } else if (l) {
            if (!b || l->sha != *b) up.push_back(key);        // 8, 10: new or changed here
        } else {
            st.drop(key);                                      // 9: gone on both sides
        }
        // 5 (deleted here, the cloud's as it was) and 7 (deleted in the cloud, here as it was): left as they are.
    }
    if (when_ == When::kExit) {
        left_ += clash.size();  // decided at the next start, with the time to download
    } else if (keep_local()) {
        for (const std::string& key : clash) {
            if (keep_cloud_copy(key)) {
                up.push_back(key);
                ++conflicts_;
            } else {
                ++left_;
            }
        }
        clash.clear();
    } else {
        down.insert(down.end(), clash.begin(), clash.end());
    }
    // Each folder of the cloud is downloaded whole before any of its files goes into the home.
    std::map<std::string, std::vector<std::string>> groups;
    for (const std::string& key : down) groups[key.substr(0, key.rfind('/') + 1)].push_back(key);
    const std::set<std::string> clashes(clash.begin(), clash.end());
    for (const auto& [group, members] : groups) {
        std::map<std::string, fs::path> staged;
        if (!download(members, staged)) {
            left_ += members.size();
            std::error_code ec;
            for (const auto& kv : staged) fs::remove(kv.second, ec);
            continue;
        }
        for (const std::string& key : members) {
            const Remote& c = cloud_.at(key);
            const auto li = local_.find(key);
            fs::path to = li != local_.end() ? li->second.path : resolve(home_, (fs::path(c.map->mac) / c.tail).string());
            if (clashes.count(key)) {
                std::string kept;
                if (!keep_conflict(li->second, kept)) {
                    say("%s changed here and in the cloud, and could not be kept in %s: left as it is",
                        li->second.path.c_str(), kept.c_str());
                    ++left_;
                    continue;
                }
                say("%s changed here and in the cloud: the cloud's copy taken, this one kept as %s",
                    li->second.path.c_str(), kept.c_str());
                ++conflicts_;
            }
            std::error_code ec;
            fs::create_directories(to.parent_path(), ec);
            fs::rename(staged.at(key), to, ec);
            if (ec) {
                say("%s could not be put in place (%s)", to.c_str(), ec.message().c_str());
                ++left_;
                continue;
            }
            st.set(key, c.sha);
            ++done_down_;
        }
    }
    std::error_code ec;
    fs::remove_all(fs::path(data_) / kStaging, ec);
    if (!up.empty()) upload(up, st);
    if (done_down_ || done_up_ || conflicts_ || left_) {
        say("Steam Cloud saves: %zu downloaded, %zu uploaded, %zu conflict(s) kept in %s/%s, %zu left for the next sync",
            done_down_, done_up_, conflicts_, data_.c_str(), kConflicts, left_);
    } else {
        say("Steam Cloud saves in step with the cloud");
    }
}

bool synced_two_way(const std::string& data_dir) {
    std::error_code ec;
    return fs::exists(fs::path(data_dir) / kState, ec);
}

// A sync of a data folder that syncs two-way.
void sync(const std::string& data_dir, When when) {
    const char* client = std::getenv("STEAM_COMPAT_CLIENT_INSTALL_PATH");
    const char* app = std::getenv("SteamAppId");
    if (!client || !*client || !app || !*app) return;
    const std::string path = data_dir + "/" + kState;
    State st;
    if (!load_state(path, st)) {
        say("%s is damaged: nothing synced (delete it to sync again from the start)", path.c_str());
        return;
    }
    Sync s(data_dir, static_cast<uint32_t>(std::strtoul(app, nullptr, 10)), when);
    if (!s.prepare(client)) return;
    if (s.owner() != st.owner) {
        say("these saves are synced with another Steam account's cloud: not synced while signed in as this one");
        return;
    }
    if (when == When::kStart) s.log_unmapped();
    s.run(st);
    if (!save_state(path, st)) say("%s could not be written", path.c_str());
}

}  // namespace

bool autocloud_start(const std::string& data_dir, const std::function<void()>& archive_pull) {
    if (synced_two_way(data_dir)) {
        if (cloud_saves_mode() == "import") {
            say("MACHLATOR_CLOUD_SAVES=import is not used: the game's saves sync two-way with its Steam Cloud");
        }
        sync(data_dir, When::kStart);
        return true;
    }
    const char* client = std::getenv("STEAM_COMPAT_CLIENT_INSTALL_PATH");
    const char* app = std::getenv("SteamAppId");
    const uint32_t appid = app ? static_cast<uint32_t>(std::strtoul(app, nullptr, 10)) : 0;
    if (!client || !*client || !appid || cloud_saves_mode() != "sync") return false;
    // The home's archive first: the saves another device kept there are in the home before it is compared.
    archive_pull();
    Sync s(data_dir, appid, When::kEnter);
    if (!s.prepare(client)) return false;  // tried again at the next start
    State st;
    st.owner = s.owner();
    if (!s.take_windows_saves(client)) return false;  // tried again at the next start
    s.seed(st);
    const std::string path = data_dir + "/" + kState;
    if (!save_state(path, st)) {
        say("%s could not be written: Steam Cloud saves not synced two-way", path.c_str());
        return false;
    }
    say("the game's saves now sync two-way with its Steam Cloud (the home's own copy in the cloud is no longer used; "
        "delete %s to go back)", path.c_str());
    s.log_unmapped();
    s.run(st);
    if (!save_state(path, st)) say("%s could not be written", path.c_str());
    return true;
}

bool autocloud_finish(const std::string& data_dir) {
    if (!synced_two_way(data_dir)) return false;
    if (now_ns() >= quit_limit()) {
        say("no time left after Steam's Stop: nothing synced until the next start");
    } else {
        sync(data_dir, When::kExit);
    }
    return true;
}

}  // namespace cloud_detail

void cloud_quit_requested() {
    int64_t none = 0;
    cloud_detail::g_quit_ns.compare_exchange_strong(none, cloud_detail::now_ns());
}

}  // namespace machlator::linux_host
