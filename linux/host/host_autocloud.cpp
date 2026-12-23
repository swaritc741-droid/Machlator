// Two-way sync of the game's Steam Auto-Cloud files with the cloud, where the game's Steam Cloud rules place them on
// macOS. Steam's Linux client cannot do it for a Mac game run through a compatibility tool: it has no Mac folders, so
// it skips every rule with a macOS root override ("ResolvePath failed"), at launch and at exit. The game's process does
// it instead, through the signed-in Steam client's own service calls (ISteamUnifiedMessages: Cloud.EnumerateUserFiles,
// the upload batch calls) and its HTTP client (ISteamHTTP: the files' downloads and uploads), as the Steam client does
// for its own sync. Online only; offline, saves stay here and are synced at the next online start. A game Steam
// stopped (Exit Game) is killed two seconds later, too soon for an upload: its saves go up at the next start, unless
// the host's helper syncs after the game (MACHLATOR_CLOUD_HELPER, start_helper).
//
// For each file, three hashes decide: here (L), in the cloud (C), and the one both sides last had (B, the base, kept in
// cloud.autocloud). The side that changed since B wins; a file changed on both sides (or made on both without a base)
// is a conflict: at start the cloud's copy replaces it and this one is kept in windows-cloud-conflicts/ (or, with
// MACHLATOR_SYNC_RESOLVE=local, this one is uploaded and the cloud's kept there), at exit it is left for the next
// start.
//
// Deletions go both ways, as with Steam's own sync. A file the game deleted while it ran (here after the start sync,
// as cloud.autocloud-launch records, and gone at the exit sync, or at the next start if that exit sync did not
// finish) is deleted in the cloud. A file deleted here without such a record (between sessions, or in a session
// whose start was not synced) is taken from the cloud again at the next start. Once the game has ended the record
// keeps only the files it deleted (narrow_launch); if neither the game nor the helper got to that (a crash with no
// helper), it keeps them all, and a file deleted before the next start is then deleted in the cloud too. A file
// deleted in the cloud is taken out of the home at the next sync. Both ways a copy is kept: the file taken out of the
// home, or the cloud's copy, downloaded before it is deleted there (the deletion waits for the next sync if it cannot
// be). They go in windows-cloud-deleted/<the sync's time>/, which keeps the last kGenerations syncs that kept one.

#include "host_cloud.hpp"
#include "host_cloud_internal.hpp"

#include <dlfcn.h>
#include <strings.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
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

extern char** environ;

namespace machlator::linux_host {
namespace cloud_detail {
namespace {

constexpr const char* kState = "cloud.autocloud";
constexpr const char* kStaging = "windows-cloud-staging";
constexpr const char* kConflicts = "windows-cloud-conflicts";
constexpr const char* kDeleted = "windows-cloud-deleted";  // the deleted files' copies, a folder per sync
constexpr size_t kGenerations = 5;  // the syncs whose deleted files kDeleted keeps
constexpr const char* kLaunch = "cloud.autocloud-launch";  // the files here after the start sync, for the exit sync
constexpr const char* kBatch = "cloud.autocloud-batch";  // the upload batch open now, closed at the next sync if left
constexpr const char* kLock = "cloud.autocloud-lock";
constexpr uint64_t kMaxFile = 1ull << 30;
constexpr int kStallSeconds = 60;  // a transfer with no byte moving for this long fails (Steam's HTTP client)

int64_t now_ns() {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}
constexpr int64_t kSecond = 1000000000;
int64_t in(int64_t seconds) { return now_ns() + seconds * kSecond; }
// Set at Steam's Stop. Steam asks a game to quit with SIGINT, sends SIGTERM a second later (a second signal ends the
// process, host_main.cpp) and kills it about a second after that: no upload is begun after the Stop, and the waits of
// one under way end at once, so the second left goes to closing its batch.
std::atomic<bool> g_quit{false};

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
// 1 BLoggedOn, 2 GetSteamID. ISteamRemoteStorage016: 20 GetQuota, 21 IsCloudEnabledForAccount, 22 IsCloudEnabledForApp.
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

    // False, logged, without a signed-in client that is online with Steam Cloud on for the account and the game.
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
            logged_on_ = su && fn<bool>(su, 1)(su);  // false in offline mode
            um_ = generic("STEAMUNIFIEDMESSAGES_INTERFACE_VERSION001");
            http_ = generic("STEAMHTTP_INTERFACE_VERSION003");
        }
        if (!rs_ || !um_ || !http_ || (steam_id_ >> 52) != 0x011) {  // an individual account of the public universe
            say("the Steam client has no signed-in user: Steam Cloud saves not synced");
            return false;
        }
        if (!logged_on_) {
            say("Steam is offline: saves stay here and are synced at the next start with Steam online");
            return false;
        }
        if (!fn<bool>(rs_, 21)(rs_) || !fn<bool>(rs_, 22)(rs_)) {
            say("Steam Cloud is off for this account or game: saves stay here and are synced at the next start with "
                "Steam Cloud on");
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

    // A Cloud service method: its EResult (1: OK, with the answer in `out`; 0: no answer by `deadline`, or by Steam's
    // Stop unless `past_stop`).
    int call(const char* method, const Pb& body, Fields& out, int64_t deadline, bool past_stop = false) {
        const uint64_t h = fn<uint64_t, const char*, const void*, uint32_t, uint64_t>(um_, 0)(
            um_, method, body.b.data(), static_cast<uint32_t>(body.b.size()), ++context_);
        if (!h) return 0;
        uint32_t size = 0;
        int32_t result = 0;
        while (!fn<bool, uint64_t, uint32_t*, int32_t*>(um_, 1)(um_, h, &size, &result)) {
            if (!wait(deadline, past_stop)) {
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

    // An HTTP request through Steam: true with the status and body when it was answered by `deadline` and before
    // Steam's Stop. It fails by itself after kStallSeconds without a byte moving.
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
            answered = wait(deadline, false);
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
    // The pipe's callbacks taken (none is for this code), then a short sleep; false once `deadline` passed, or at
    // Steam's Stop unless `past_stop`.
    bool wait(int64_t deadline, bool past_stop) {
        alignas(8) uint8_t msg[32];  // CallbackMsg_t
        while (next_callback_(pipe_, msg)) free_callback_(pipe_);
        if (now_ns() >= deadline || (!past_stop && g_quit.load())) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return true;
    }
    void* client_ = nullptr;
    void *rs_ = nullptr, *um_ = nullptr, *http_ = nullptr;
    int32_t pipe_ = 0, user_ = 0;
    uint64_t steam_id_ = 0, context_ = 0;
    bool logged_on_ = false;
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
    bool prepare() {
        if (!svc_.connect()) return false;
        close_left_batch();
        if (!cloud_rules(appid_, std::to_string(svc_.account()), rules_)) return false;
        if (rules_.empty()) {
            say("the game has no Steam Cloud rules for macOS: nothing synced");
            return false;
        }
        maps_ = mappings(rules_);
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
        if (!import_by_cloud_rules(home_, user, app, rules_, Take::kNew, failed)) return true;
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
    // A batch this device left open (the process killed during an upload) blocks the game's uploads on every device:
    // completed as failed, which keeps the files committed in it.
    void close_left_batch() {
        std::string raw, why;
        if (!read_whole(fs::path(data_) / kBatch, raw, why)) return;
        const int r = complete(std::strtoull(raw.c_str(), nullptr, 10), false);
        if (r == 1) say("an upload cut short here was closed");
        else if (r == 9) say("an upload cut short here was not open any more");
        else say("an upload cut short here could not be closed (EResult %d): tried again at the next sync", r);
    }
    // The batch completed (`ok`: all its files went up), also after Steam's Stop. Its record is removed once Steam
    // closed it (1) or has no such batch open (9), and kept otherwise for the next sync to close it.
    int complete(uint64_t batch, bool ok) {
        Fields done;
        const int r = svc_.call("Cloud.CompleteAppUploadBatchBlocking#1",
                                Pb().num(1, appid_).num(2, batch).num(3, ok ? 1 : 2), done, in(60), true);
        if (r == 1 || r == 9) {
            std::error_code ec;
            fs::remove(fs::path(data_) / kBatch, ec);
        }
        return r;
    }
    bool list_cloud();
    bool list_home();
    bool download(const std::vector<std::string>& keys, std::map<std::string, fs::path>& staged);
    void upload(const std::vector<std::string>& keys, const std::vector<std::string>& gone, State& st);
    void read_launch();
    void write_launch() const;
    std::string rules_id() const;
    bool keep_conflict(const Local& l, std::string& kept);
    bool keep_cloud(const std::string& key, const fs::path& to);
    std::vector<fs::path> generations() const;
    const fs::path& generation();

    std::string data_;
    fs::path home_;
    uint32_t appid_;
    When when_;
    Service svc_;
    std::vector<CloudRule> rules_;
    std::vector<Mapping> maps_;
    std::map<std::string, Remote> cloud_;
    std::map<std::string, Local> local_;
    std::set<std::string> windows_;  // taken from the Windows build's saves at the first sync
    std::set<const Mapping*> present_;  // the rules whose folder is in the home
    std::set<std::string> launch_;  // the files here after the session's start sync (kLaunch)
    // For the launch record, each with its path in the home: at start the files here after the sync; at exit only the
    // deletions left for the cloud.
    std::map<std::string, std::string> here_;
    fs::path generation_;  // this sync's folder in kDeleted, once made
    size_t done_down_ = 0, done_up_ = 0, conflicts_ = 0, left_ = 0, deleted_here_ = 0, deleted_cloud_ = 0,
           restored_ = 0, return_ = 0;
};

bool Sync::list_cloud() {
    uint64_t total = 0, seen = 0;
    for (;;) {
        Fields out;
        const int r = svc_.call("Cloud.EnumerateUserFiles#1", Pb().num(1, appid_).num(2, 1).num(3, 500).num(4, seen),
                                out, in(60));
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
        // A rule's folder that is not here has no files; an error once its listing began leaves it open which it has.
        if (!fs::is_directory(dir, ec)) {
            if (unreadable(ec)) {
                say("%s could not be listed (%s): nothing synced", dir.c_str(), ec.message().c_str());
                return false;
            }
            continue;
        }
        present_.insert(&m);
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
        if (ec) {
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
        if (c.size > 0 && (!svc_.http(kGet, c.url, {}, nullptr, status, body, in(600 + int64_t(c.size >> 13))) ||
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

// The cloud's copy of `key`, downloaded to `to`.
bool Sync::keep_cloud(const std::string& key, const fs::path& to) {
    std::map<std::string, fs::path> staged;
    if (!download({key}, staged)) return false;
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    if (!ec) fs::rename(staged.at(key), to, ec);
    if (ec) say("the cloud's copy of %s could not be kept in %s (%s)", cloud_.at(key).name.c_str(), to.c_str(),
                ec.message().c_str());
    return !ec;
}

// The folders of deleted files' copies, oldest first: only those named as generation() names them,
// <YYYYMMDD-HHMMSS>[-<n>], so that no other folder there is counted or removed.
std::vector<fs::path> Sync::generations() const {
    const auto ours = [](const std::string& n) {
        const auto digits = [&](size_t from, size_t to) {
            for (size_t i = from; i < to; ++i) {
                if (!std::isdigit(static_cast<unsigned char>(n[i]))) return false;
            }
            return true;
        };
        return n.size() >= 15 && digits(0, 8) && n[8] == '-' && digits(9, 15) &&
               (n.size() == 15 || (n.size() > 16 && n[15] == '-' && digits(16, n.size())));
    };
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator it(fs::path(data_) / kDeleted, ec), end; !ec && it != end; it.increment(ec)) {
        if (ours(it->path().filename().string()) && it->is_directory(ec)) out.push_back(it->path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

// This sync's folder for the deleted files' copies, windows-cloud-deleted/<date-time>: named on first use, made by the
// first copy put in it. Named to sort after every one there, so that the oldest are the first by name: a second
// folder within the same second (or with a clock set back) takes the last one's time and a number after its own.
const fs::path& Sync::generation() {
    if (!generation_.empty()) return generation_;
    char name[48];
    const std::time_t now = std::time(nullptr);
    std::strftime(name, sizeof(name), "%Y%m%d-%H%M%S", std::localtime(&now));
    const std::vector<fs::path> old = generations();
    const std::string last = old.empty() ? std::string() : old.back().filename().string();
    if (last >= name) {
        const int n = last.size() > 16 ? std::atoi(last.c_str() + 16) : 1;
        std::snprintf(name, sizeof(name), "%s-%03d", last.substr(0, 15).c_str(), n + 1);
    }
    generation_ = fs::path(data_) / kDeleted / name;
    return generation_;
}

// `keys` uploaded and `gone` deleted in the cloud: one batch per folder of the cloud, as Steam syncs one rule's files.
void Sync::upload(const std::vector<std::string>& keys, const std::vector<std::string>& gone, State& st) {
    char host[256] = "machlator";
    ::gethostname(host, sizeof(host) - 1);
    struct Group {
        std::vector<std::string> ups, gone;
    };
    std::map<std::string, Group> groups;
    for (const std::string& key : keys) groups[key.substr(0, key.rfind('/') + 1)].ups.push_back(key);
    for (const std::string& key : gone) groups[key.substr(0, key.rfind('/') + 1)].gone.push_back(key);
    size_t waiting = keys.size() + gone.size();  // files of this group and the ones after it
    for (const auto& [group, g] : groups) {
        waiting -= g.ups.size() + g.gone.size();
        struct Out {
            std::string key, name, data, sha;
            uint64_t time;
            uint32_t platforms;
        };
        std::vector<Out> outs;
        uint64_t bytes = 0, replaced = 0;
        for (const std::string& key : g.ups) {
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
        if (uint64_t free = 0; !outs.empty() && svc_.available(free) && bytes > free + replaced) {
            say("the files of %s (%llu bytes) do not fit the game's Steam Cloud (%llu bytes free): not uploaded",
                group.c_str(), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(free));
            left_ += outs.size();
            outs.clear();
        }
        if (outs.empty() && g.gone.empty()) continue;
        // Not begun after Steam's Stop: the process is killed before it ends, and a batch left open blocks the
        // game's uploads on every device until it is completed.
        if (g_quit.load()) {
            say("the game was asked to stop: %s is synced at the next start", group.c_str());
            left_ += outs.size() + g.gone.size();
            continue;
        }
        Pb begin;
        begin.num(1, appid_).str(2, host);
        for (const Out& o : outs) begin.str(3, o.name);
        for (const std::string& key : g.gone) begin.str(4, cloud_.at(key).name);
        Fields b;
        // Not given up at Steam's Stop: a batch begun without its id known could not be closed. 108: another upload
        // of the game's cloud is open (one left open by a killed process stays so for about half an hour, unless the
        // device that began it completes it).
        const int r = svc_.call("Cloud.BeginAppUploadBatch#1", begin, b, in(60), true);
        if (r != 1) {
            say("the upload of %s could not begin (EResult %d): synced at the next sync", group.c_str(), r);
            left_ += outs.size() + g.gone.size() + waiting;
            return;
        }
        const uint64_t batch = b.num(1);
        // The record is written before any file is sent; a batch whose record cannot be written is closed at once.
        const std::string open = (fs::path(data_) / kBatch).string(), id = std::to_string(batch) + "\n";
        if (!write_file(open, std::vector<uint8_t>(id.begin(), id.end()))) {
            say("%s could not be written: nothing uploaded", open.c_str());
            complete(batch, false);
            left_ += outs.size() + g.gone.size() + waiting;
            return;
        }
        bool all = true;
        // The deletions first: one call each, none waits behind an upload.
        size_t d = 0;
        for (; d < g.gone.size() && !g_quit.load(); ++d) {
            const std::string& key = g.gone[d];
            Fields f;
            if (svc_.call("Cloud.ClientDeleteFile#1", Pb().num(1, appid_).str(2, cloud_.at(key).name).num(3, 1)
                              .num(4, batch), f, in(60)) == 1) {
                st.drop(key);
                here_.erase(key);
                ++deleted_cloud_;
            } else {
                say("%s could not be deleted in the cloud: deleted at the next sync", cloud_.at(key).name.c_str());
                all = false;
                ++left_;
            }
        }
        if (d < g.gone.size()) {
            all = false;
            left_ += g.gone.size() - d;
        }
        size_t i = 0;
        // Steam's Stop ends the upload of the file under way (its waits end): the second left goes to closing the
        // batch, with that file and the ones after it left for the next start.
        for (; i < outs.size() && !g_quit.load(); ++i) {
            const Out& o = outs[i];
            std::array<uint8_t, 20> raw{};
            for (size_t k = 0; k < 20; ++k) {
                raw[k] = static_cast<uint8_t>(std::stoi(o.sha.substr(k * 2, 2), nullptr, 16));
            }
            const std::string sha(raw.begin(), raw.end());
            Fields f;
            int rr = svc_.call("Cloud.ClientBeginFileUpload#1",
                               Pb().num(1, appid_).num(2, o.data.size()).num(3, o.data.size()).str(4, sha).num(5, o.time)
                                   .str(6, o.name).num(7, o.platforms).num(10, 0).num(13, batch),
                               f, in(60));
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
                                 in(600 + static_cast<int64_t>(body.size() >> 13))) &&
                       status >= 200 && status < 300;
                if (!sent) {
                    say("%s could not be uploaded (HTTP %d)", o.name.c_str(), status);
                    break;
                }
            }
            if (g_quit.load()) break;
            Fields c;
            const int cr = svc_.call("Cloud.ClientCommitFileUpload#1",
                                     Pb().num(1, sent).num(2, appid_).str(3, sha).str(4, o.name), c, in(60), true);
            if (sent && cr == 1 && c.num(1)) {
                st.set(o.key, o.sha);
                ++done_up_;
            } else {
                all = false;
                ++left_;  // at the next sync; the files after it are still sent
            }
        }
        if (i < outs.size()) {
            all = false;
            left_ += outs.size() - i;
        }
        if (const int c = complete(batch, all); c != 1 && c != 9) {  // its record kept: no batch is begun over it
            left_ += waiting;
            return;
        }
    }
}

// The rules the launch record was made under, as one hash: a record made under others (a game update moved a folder)
// says nothing about the files here now.
std::string Sync::rules_id() const {
    std::string all;
    for (const Mapping& m : maps_) {
        all += m.prefix + '\n' + m.mac + '\n' + m.pattern + (m.recursive ? "\n1\n" : "\n0\n");
    }
    return sha1_hex(all);
}

// The files here after the session's start sync: "machlator-autocloud-launch 1", "rules <rules_id>", then a line each,
// "<name>\t<its path in the home>". None (a file missing, damaged or made under other rules): no file is deleted in the
// cloud.
void Sync::read_launch() {
    std::ifstream f(fs::path(data_) / kLaunch);
    std::string line;
    if (!std::getline(f, line) || line != "machlator-autocloud-launch 1") return;
    if (!std::getline(f, line) || line != "rules " + rules_id()) return;
    while (std::getline(f, line)) {
        const size_t tab = line.find('\t');
        if (tab == std::string::npos) {
            launch_.clear();
            return;
        }
        launch_.insert(line.substr(0, tab));
    }
}

// After a start sync, the files here, for the session's exit sync; after an exit sync, the deletions it left for the
// next start, or none.
void Sync::write_launch() const {
    const fs::path path = fs::path(data_) / kLaunch;
    std::error_code ec;
    if (when_ == When::kExit && here_.empty()) {
        fs::remove(path, ec);
        return;
    }
    std::string s = "machlator-autocloud-launch 1\nrules " + rules_id() + "\n";
    for (const auto& [key, rel] : here_) s += key + "\t" + rel + "\n";
    if (!write_file(path.string(), std::vector<uint8_t>(s.begin(), s.end()))) {
        say("%s could not be written: files deleted here in this session are not deleted in the cloud", path.c_str());
        fs::remove(path, ec);
    }
}

void Sync::run(State& st) {
    read_launch();
    std::vector<std::string> down, up, clash, gone, removed;
    std::set<std::string> restore;
    const auto rel = [](const Mapping& m, const std::string& tail) {
        return (fs::path(m.mac) / tail).generic_string();
    };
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
        if (l && when_ != When::kExit) here_[key] = rel(*l->map, l->tail);
        if (l && c && l->sha == c->sha) {
            st.set(key, l->sha);  // 1: the same on both sides
        } else if (l && c) {
            if (b && l->sha == *b) down.push_back(key);       // 2: changed in the cloud
            else if (b && c->sha == *b) up.push_back(key);    // 3: changed here
            else clash.push_back(key);                         // 4, 12: changed on both sides, or made on both
        } else if (c) {
            if (!b || c->sha != *b) {
                down.push_back(key);                           // 6, 11: new or changed in the cloud
            } else if (launch_.count(key) && present_.count(c->map)) {
                gone.push_back(key);                           // 5: deleted here in a session: deleted in the cloud
            } else if (when_ != When::kExit) {
                down.push_back(key);                           // 5 without a record of it: the cloud's comes back
                restore.insert(key);
            } else {
                ++return_;                                     // ... at the next start
            }
        } else if (l) {
            if (!b || l->sha != *b) up.push_back(key);        // 8, 10: new or changed here
            // 7: deleted in the cloud, here as it was: taken out (a seeded file here was never in the cloud)
            else if (!st.seeded.count(key)) removed.push_back(key);
        } else {
            st.drop(key);                                      // 9: gone on both sides
        }
    }
    if (when_ == When::kExit) {
        left_ += clash.size();  // decided at the next start, with the time to download
    } else if (keep_local()) {
        for (const std::string& key : clash) {
            // The cloud's copy kept beside the copies keep_conflict keeps: <its path in the home>.<hash>.
            const Local& l = local_.at(key);
            const fs::path to = fs::path(data_) / kConflicts /
                (l.path.lexically_relative(home_).generic_string() + "." + cloud_.at(key).sha.substr(0, 12));
            if (keep_cloud(key, to)) {
                say("%s changed here and in the cloud: this copy is uploaded, the cloud's kept as %s", l.path.c_str(),
                    to.c_str());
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
            if (when_ != When::kExit) here_[key] = rel(*c.map, c.tail);
            restored_ += restore.count(key);
            ++done_down_;
        }
    }
    std::error_code ec;
    // Deleted in the cloud: out of the home, into this sync's folder of deleted files.
    for (const std::string& key : removed) {
        const Local& l = local_.at(key);
        const fs::path to = generation() / l.path.lexically_relative(home_);
        fs::create_directories(to.parent_path(), ec);
        if (!ec) fs::rename(l.path, to, ec);
        if (ec) {
            say("%s, deleted in the cloud, could not be taken out of the home (%s): left", l.path.c_str(),
                ec.message().c_str());
            ++left_;
            continue;
        }
        st.drop(key);
        here_.erase(key);
        ++deleted_here_;
    }
    // Deleted here: the cloud's copy is kept in the same folder before it is deleted there, and before the batch opens
    // (an open batch holds back the game's uploads everywhere). One that cannot be kept is not deleted. A deletion left
    // for a later sync stays in the launch record.
    std::vector<std::string> kept;
    for (const std::string& key : gone) {
        const Remote& c = cloud_.at(key);
        here_[key] = rel(*c.map, c.tail);
        if (g_quit.load()) {
            ++left_;
            continue;
        }
        // A copy already kept with the cloud's content (a deletion that failed after it) is not downloaded again, if
        // it is in the newest folder: this sync can make a new one, but never removes that one.
        const std::vector<fs::path> gens = generations();
        std::string data, why;
        const bool have = !gens.empty() && read_whole(gens.back() / here_[key], data, why) && sha1_hex(data) == c.sha;
        if (!have && !keep_cloud(key, generation() / here_[key])) {
            say("%s was not deleted in the cloud: its copy could not be kept first; deleted at the next sync",
                c.name.c_str());
            ++left_;
            continue;
        }
        kept.push_back(key);
    }
    fs::remove_all(fs::path(data_) / kStaging, ec);
    if (!up.empty() || !kept.empty()) upload(up, kept, st);
    // Once this sync's folder holds a copy, the oldest past the last kGenerations are removed.
    if (!generation_.empty() && fs::exists(generation_, ec)) {
        const std::vector<fs::path> all = generations();
        for (size_t i = 0; i + kGenerations < all.size(); ++i) fs::remove_all(all[i], ec);
    }
    const bool moved = done_down_ || done_up_ || deleted_cloud_ || deleted_here_ || conflicts_ || left_;
    if (moved) {
        say("Steam Cloud saves: %zu downloaded, %zu uploaded, %zu deleted in the cloud, %zu deleted here (both kept in "
            "%s), %zu conflict(s) kept in %s/%s, %zu left for the next sync", done_down_, done_up_, deleted_cloud_,
            deleted_here_, (fs::exists(generation_, ec) ? generation_ : fs::path(data_) / kDeleted).c_str(), conflicts_,
            data_.c_str(), kConflicts, left_);
    }
    if (restored_) {
        say("Steam Cloud saves: %zu file(s) missing here with no record of the game deleting them: taken from the "
            "cloud again", restored_);
    }
    if (return_) {
        say("Steam Cloud saves: %zu file(s) deleted here with no record of the game deleting them: the cloud's copy "
            "comes back at the next start", return_);
    }
    if (!moved && !return_) say("Steam Cloud saves in step with the cloud");
    write_launch();
}

bool synced_two_way(const std::string& data_dir) {
    std::error_code ec;
    return fs::exists(fs::path(data_dir) / kState, ec);
}

// A sync of a data folder that syncs two-way.
void sync(const std::string& data_dir, When when) {
    const char* app = std::getenv("SteamAppId");
    if (!app || !*app) return;
    const std::string path = data_dir + "/" + kState;
    State st;
    if (!load_state(path, st)) {
        say("%s is damaged: nothing synced (delete it to sync again from the start)", path.c_str());
        return;
    }
    Sync s(data_dir, static_cast<uint32_t>(std::strtoul(app, nullptr, 10)), when);
    if (!s.prepare()) return;
    if (s.owner() != st.owner) {
        say("these saves are synced with another Steam account's cloud: not synced while signed in as this one");
        return;
    }
    if (when == When::kStart) s.log_unmapped();
    s.run(st);
    if (!save_state(path, st)) say("%s could not be written", path.c_str());
}

// --- the exit sync outside the game: the host's helper ---------------------------------------------------------------

// Held by the game for its whole life (the kernel lets go when its process ends, however it ends) and by a sync after
// it: the exit sync reads the saves once the game is done with them, and one sync of a data folder runs at a time. Not
// inherited by the programs the game starts.
bool g_locked = false;
// False when it was not had by `until` (INT64_MAX: until it is free, or a stop signal); true when held (g_locked), or
// when it cannot be opened (synced without it, and without a helper).
bool hold_lock(const std::string& data_dir, int64_t until) {
    const std::string path = (fs::path(data_dir) / kLock).string();
    std::error_code ec;
    fs::create_directories(data_dir, ec);
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        say("%s could not be opened (%s)", path.c_str(), std::strerror(errno));
        return true;
    }
    for (;;) {
        // A signal ends a blocking wait (EINTR, no SA_RESTART): the stop is looked at again.
        if (::flock(fd, until == INT64_MAX ? LOCK_EX : LOCK_EX | LOCK_NB) == 0) return g_locked = true;
        if ((errno != EWOULDBLOCK && errno != EINTR) || g_quit.load() || now_ns() >= until) break;
        if (until != INT64_MAX) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    ::close(fd);
    return false;
}

// What the exit sync needs from the game's environment, given to it on its command line (a helper that starts it as
// a service, as systemd-run does, passes it no environment).
constexpr const char* kHelperEnv[] = {"SteamAppId", "STEAM_COMPAT_CLIENT_INSTALL_PATH", "MACHLATOR_STEAM_LIBDIR",
                                      "MACHLATOR_SYNC_RESOLVE"};
bool g_helper = false;  // started

// MACHLATOR_CLOUD_HELPER, set by the system: one program (not split into words; empty: off) that starts a command
// outside the game's processes, which Steam's Exit Game kills about two seconds after asking them to quit. After the
// start sync of a folder that syncs two-way, with the folder's lock held, it is run as
//   <helper> <this machlator> --cloud-sync-exit --data <data folder> [NAME=VALUE...]
// and that sync waits for the game to end, however it ends, then uploads what the game's own exit sync did not (after
// Exit Game, or a crash). The contract with the helper:
// - the arguments may change between versions: it passes them all on, unchanged and in order;
// - it starts the command as the same user, with the game's view of the files and of the running Steam client; the
//   environment and working folder need not be kept (what the sync needs is on its command line), so
//   `systemd-run --user --collect --expand-environment=no -- "$@"` (systemd 254 or later) is enough;
// - it returns promptly: it is waited for up to 10 s, then killed, and its exit status only changes what is logged;
// - nothing breaks if the command runs more than once or never (one sync of a data folder runs at a time; what is not
//   uploaded goes up at the next start), and SIGTERM stops it safely;
// - a start of the game waits up to a minute for it, then starts without syncing.
void start_helper(const std::string& data_dir) {
    const char* helper = std::getenv("MACHLATOR_CLOUD_HELPER");
    if (!helper || !*helper || !g_locked) return;
    std::error_code ec;
    const fs::path self = fs::read_symlink("/proc/self/exe", ec);
    std::vector<std::string> args{helper, self.string(), "--cloud-sync-exit", "--data", data_dir};
    for (const char* name : kHelperEnv) {
        if (const char* v = std::getenv(name)) args.push_back(std::string(name) + "=" + v);
    }
    std::vector<char*> argv;
    for (std::string& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    int status = -1;
    if (!ec && ::posix_spawnp(&pid, helper, nullptr, nullptr, argv.data(), environ) == 0) {
        const int64_t until = in(10);
        pid_t done;
        while ((done = ::waitpid(pid, &status, WNOHANG)) == 0 && now_ns() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (done == 0) {  // a helper that runs the sync itself would hold the game back
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
            status = -1;
        } else if (done < 0) {
            status = -1;
        }
    }
    if (status == 0) {
        g_helper = true;
        say("the saves are synced again after the game by %s (its log: %s/logs/cloud-helper.txt)", helper,
            data_dir.c_str());
    } else {
        say("%s did not start the sync after the game: after Steam's Stop, the saves go up at the next start", helper);
    }
}

}  // namespace

bool autocloud_start(const std::string& data_dir, const std::function<void()>& archive_pull) {
    const bool two_way = synced_two_way(data_dir);
    if (!two_way && cloud_saves_mode() != "sync") return false;
    // A sync after the game's last session (its helper) may still be under way.
    if (!hold_lock(data_dir, in(60))) {
        if (!g_quit.load()) say("the saves are still being synced after the game's last session: not synced now");
        return true;
    }
    if (two_way) {
        if (cloud_saves_mode() == "import") {
            say("MACHLATOR_CLOUD_SAVES=import is not used: the game's saves sync two-way with its Steam Cloud");
        }
        sync(data_dir, When::kStart);
        start_helper(data_dir);
        return true;
    }
    const char* client = std::getenv("STEAM_COMPAT_CLIENT_INSTALL_PATH");
    const char* app = std::getenv("SteamAppId");
    const uint32_t appid = app ? static_cast<uint32_t>(std::strtoul(app, nullptr, 10)) : 0;
    if (!client || !*client || !appid) return false;
    // The home's archive first: the saves another device kept there are in the home before it is compared.
    archive_pull();
    Sync s(data_dir, appid, When::kEnter);
    if (!s.prepare()) return false;  // tried again at the next start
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
    start_helper(data_dir);
    return true;
}

// Once the game has ended, before anything else (a sync after it may fail, or there may be no time for one): the launch
// record keeps only the files no longer here, which the game deleted in its session, so that a file deleted after it
// ended (by the player, before the next start) is not taken for one.
void narrow_launch(const std::string& data_dir) {
    const fs::path path = fs::path(data_dir) / kLaunch, home = fs::path(data_dir) / "home";
    std::ifstream f(path);
    std::string head, rules, line, s;
    if (!std::getline(f, head) || !std::getline(f, rules)) return;
    s = head + "\n" + rules + "\n";
    size_t kept = 0;
    while (std::getline(f, line)) {
        const size_t tab = line.find('\t');
        std::error_code ec;
        // One that cannot be looked at is left out: it is not deleted in the cloud.
        if (tab == std::string::npos || fs::exists(resolve(home, line.substr(tab + 1)), ec) || ec) continue;
        s += line + "\n";
        ++kept;
    }
    f.close();
    std::error_code ec;
    if (!kept || !write_file(path.string(), std::vector<uint8_t>(s.begin(), s.end()))) fs::remove(path, ec);
}

bool autocloud_finish(const std::string& data_dir) {
    if (!synced_two_way(data_dir)) return false;
    if (g_quit.load()) {
        if (g_locked) narrow_launch(data_dir);
        say("the game was asked to stop: its saves are uploaded %s", g_helper ? "after it, by the helper" :
            "at the next start");
    } else if (!g_locked && !hold_lock(data_dir, now_ns())) {  // not had at the start
        say("the saves are still being synced after the game's last session: synced at the next start");
    } else {
        narrow_launch(data_dir);
        sync(data_dir, When::kExit);
    }
    return true;
}

}  // namespace cloud_detail

void cloud_quit_requested() { cloud_detail::g_quit.store(true); }

int cloud_sync_exit(int argc, char** argv) {
    using namespace cloud_detail;
    std::string data;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--data" && i + 1 < argc) {
            data = argv[++i];
            continue;
        }
        for (const char* name : kHelperEnv) {
            const size_t n = std::strlen(name);
            if (a.compare(0, n, name) == 0 && a.size() > n && a[n] == '=') setenv(name, a.c_str() + n + 1, 1);
        }
    }
    if (data.empty()) return 2;
    // Its own log in the data folder (a service's output goes elsewhere), started again once past a megabyte.
    const std::string log = data + "/logs/cloud-helper.txt";
    std::error_code ec;
    fs::create_directories(data + "/logs", ec);
    const int trunc = fs::file_size(log, ec) > (1u << 20) ? O_TRUNC : 0;
    const int fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | trunc, 0644);
    if (fd >= 0) {
        ::dup2(fd, 2);
        ::close(fd);
    }
    // Stopped (the session ending, the device shutting down): an upload under way closes its batch.
    struct sigaction sa {};
    sa.sa_handler = [](int) { cloud_quit_requested(); };
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGTERM, SIGINT, SIGHUP}) ::sigaction(sig, &sa, nullptr);
    char stamp[32];
    const std::time_t now = std::time(nullptr);
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    say("%s: the sync after the game of %s waits for it to end", stamp, data.c_str());
    // A stop that came before the wait began is looked at once the lock is had.
    if (!hold_lock(data, INT64_MAX) || !g_locked) {
        say("stopped before the game ended, or %s cannot be locked: its saves are synced at the next start", kLock);
        return 1;
    }
    narrow_launch(data);
    if (g_quit.load()) {
        say("stopped before the game ended: its saves are synced at the next start");
        return 1;
    }
    if (synced_two_way(data)) sync(data, When::kExit);
    return 0;
}

}  // namespace machlator::linux_host
