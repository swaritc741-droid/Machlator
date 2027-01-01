// A stand-in steamclient.so: ISteamClient017, ISteamUser021, ISteamRemoteStorage016, ISteamUnifiedMessages001,
// ISteamHTTP003 and ISteamApps001 (the values of $FAKE_RULES, cloud_rules.txt) at the vtable slots host_cloud.cpp and
// host_autocloud.cpp call, and the pipe's call results.
// The home's archive is one file in $FAKE_CLOUD_DIR; the game's Auto-Cloud files are $FAKE_CLOUD_DIR/auto/<cloud name>
// (names compared without case, the first spelling kept), each listed with its file's time. $FAKE_CLOUD_DIR/calls
// logs the Cloud service's upload calls.
// FAKE_MODE: no_user, read_fail, damaged, cloud_off, offline (signed in, not logged on), enum_fail, short_page,
// dotdot (a name leaving its folder), busy, get_fail, corrupt, corrupt_second (the second download), refuse_first (the
// first file upload), kill_after_commit, stop_in_put (Steam's Stop as a file's upload is answered), stop_in_wait (an
// upload never answered, Steam's Stop while it is awaited), complete_lost (no answer to a batch's completion),
// refuse_delete (every deletion in the cloud), windows_only (its files are listed as Windows's).
// FAKE_ACCOUNT: the signed-in account (1). FAKE_FREE: the cloud's free bytes. FAKE_TLS=1: the files' addresses are https.
// FAKE_SLOW: milliseconds until a Cloud service call is answered. Two threads in the pipe's calls at once: noted in calls.
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {
std::string mode() { const char* m = std::getenv("FAKE_MODE"); return m ? m : ""; }
std::string path(const char* name) { return std::string(std::getenv("FAKE_CLOUD_DIR")) + "/" + name; }
std::vector<char> load(const char* name) {
    std::ifstream f(path(name), std::ios::binary);
    return std::vector<char>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
bool exists(const char* name) { return std::ifstream(path(name)).good(); }
void note(const std::string& s) { std::ofstream(path("calls"), std::ios::app) << s << "\n"; }
std::string site() { return std::getenv("FAKE_TLS") ? "https://fake" : "http://fake"; }

// A call of the pipe: Steam takes one at a time.
class Inside {
public:
    Inside() { if (n_++) note("two threads in the pipe"); }
    ~Inside() { --n_; }
private:
    static inline std::atomic<int> n_{0};
};

// $FAKE_REMOTE_DIR: the client's own folder of the game's Remote Storage, apart from the cloud.
bool rs_write(void*, const char* name, const void* d, int32_t n) {
    if (mode() == "write_fail") return false;
    if (const char* own = std::getenv("FAKE_REMOTE_DIR")) {
        const fs::path to = fs::path(own) / name;
        std::error_code ec;
        fs::create_directories(to.parent_path(), ec);
        std::ofstream(to, std::ios::binary | std::ios::trunc).write(static_cast<const char*>(d), n);
        return true;
    }
    std::ofstream(path(name), std::ios::binary | std::ios::trunc).write(static_cast<const char*>(d), n);
    return true;
}
int32_t rs_read(void*, const char* name, void* out, int32_t n) {
    if (mode() == "read_fail") return 0;
    std::vector<char> d = load(name);
    if (mode() == "damaged" && d.size() > 12) std::memset(d.data() + 8, 0xff, 4);
    const int32_t c = static_cast<int32_t>(d.size()) < n ? static_cast<int32_t>(d.size()) : n;
    std::memcpy(out, d.data(), c);
    return c;
}
bool rs_exists(void*, const char* name) {
    if (const char* own = std::getenv("FAKE_REMOTE_DIR")) {
        std::error_code ec;
        return mode() == "elsewhere" || fs::is_regular_file(fs::path(own) / name, ec);
    }
    return exists(name);
}
int32_t rs_count(void*) {
    int32_t n = 0;
    std::error_code ec;
    if (const char* own = std::getenv("FAKE_REMOTE_DIR")) {
        for (auto it = fs::recursive_directory_iterator(own, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            std::error_code e2;
            n += it->is_regular_file(e2);
        }
    }
    return n;
}
int32_t rs_size(void*, const char* name) { return static_cast<int32_t>(load(name).size()); }
bool rs_quota(void*, uint64_t* total, uint64_t* avail) {
    const char* f = std::getenv("FAKE_FREE");
    *total = 100 << 20;
    *avail = f ? std::strtoull(f, nullptr, 10) : 90 << 20;
    return true;
}
bool rs_on(void*) { return mode() != "cloud_off"; }

// --- protobuf --------------------------------------------------------------------------------------------------------
std::string varint(uint64_t v) {
    std::string b;
    do {
        b += static_cast<char>((v & 0x7f) | (v > 0x7f ? 0x80 : 0));
        v >>= 7;
    } while (v);
    return b;
}
std::string num(int f, uint64_t v) { return varint(static_cast<uint64_t>(f) << 3) + varint(v); }
std::string str(int f, const std::string& v) { return varint(static_cast<uint64_t>(f) << 3 | 2) + varint(v.size()) + v; }
struct Msg {
    std::map<int, std::vector<uint64_t>> n;
    std::map<int, std::vector<std::string>> s;
    uint64_t u(int f) const { auto it = n.find(f); return it == n.end() ? 0 : it->second[0]; }
    std::string t(int f) const { auto it = s.find(f); return it == s.end() ? "" : it->second[0]; }
};
Msg parse(const std::string& in) {
    Msg m;
    size_t i = 0;
    auto rv = [&] {
        uint64_t v = 0;
        for (int sh = 0; i < in.size(); sh += 7) {
            const auto c = static_cast<uint8_t>(in[i++]);
            v |= static_cast<uint64_t>(c & 0x7f) << sh;
            if (!(c & 0x80)) break;
        }
        return v;
    };
    while (i < in.size()) {
        const uint64_t k = rv();
        if ((k & 7) == 0) {
            m.n[static_cast<int>(k >> 3)].push_back(rv());
        } else {
            const uint64_t len = rv();
            m.s[static_cast<int>(k >> 3)].push_back(in.substr(i, len));
            i += len;
        }
    }
    return m;
}

// --- the Auto-Cloud files --------------------------------------------------------------------------------------------
std::string fold(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
fs::path auto_dir() { return path("auto"); }
std::map<std::string, std::string> listing() {  // folded name -> name
    std::map<std::string, std::string> out;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(auto_dir(), ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        if (it->is_regular_file()) {
            const std::string n = it->path().lexically_relative(auto_dir()).generic_string();
            out[fold(n)] = n;
        }
    }
    return out;
}
std::string read_all(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
std::string sha1_hex(const std::string& d) {  // by sha1sum: the test's reference
    const std::string tmp = path("sha.tmp");
    std::ofstream(tmp, std::ios::binary | std::ios::trunc) << d;
    FILE* p = popen(("sha1sum '" + tmp + "'").c_str(), "r");
    char buf[41] = {};
    if (p) {
        if (fread(buf, 1, 40, p) != 40) buf[0] = 0;
        pclose(p);
    }
    return buf;
}

std::string raw_sha(const std::string& hex) {
    std::string out;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) out += static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16));
    return out;
}

struct Upload {
    std::string name, sha, data;
    uint64_t time = 0;
};
std::map<std::string, Upload> g_uploads;  // by put path
std::mutex g_uploads_mu;                  // the phone's own requests (FakeRequest) come from other threads
int g_commits = 0;

std::string handle(const std::string& method, const Msg& in, int32_t& result) {
    result = 1;
    if (method == "Cloud.EnumerateUserFiles#1") {
        if (mode() == "enum_fail" || mode() == "offline") {  // offline: real Steam answers 2 (Fail)
            result = 2;
            return "";
        }
        const auto all = listing();
        std::string out;
        uint64_t i = 0;
        const uint64_t start = in.u(4), count = in.u(3) ? in.u(3) : 100;
        for (const auto& [key, name] : all) {
            if (i++ < start || i > start + count) continue;
            const fs::path p = auto_dir() / name;
            const std::string d = read_all(p);
            struct stat st {};
            ::stat(p.c_str(), &st);
            out += str(1, str(3, name) + num(4, static_cast<uint64_t>(st.st_mtime)) + num(5, d.size()) +
                              str(6, site() + "/get/" + name) + str(9, mode() == "windows_only" ? "Windows" : "All") +
                              str(10, sha1_hex(d)));
        }
        if (mode() == "dotdot") {
            out += str(1, str(3, "%WinMyDocuments%My Games/Game/Saves/../../x.sav") + num(4, 1) + num(5, 0) +
                              str(6, "http://fake/get/x") + str(10, "da39a3ee5e6b4b0d3255bfef95601890afd80709"));
        }
        return out + num(2, all.size() + (mode() == "short_page" || mode() == "dotdot" ? 1 : 0));
    }
    if (method == "Cloud.BeginAppUploadBatch#1") {
        std::string names;
        for (const std::string& n : in.s.count(3) ? in.s.at(3) : std::vector<std::string>()) names += " " + n;
        for (const std::string& n : in.s.count(4) ? in.s.at(4) : std::vector<std::string>()) names += " -" + n;
        note("begin" + names);
        // One open batch per cloud, as Steam keeps it (another begin is refused with 108 until it is completed).
        if (mode() == "busy" || fs::exists(path("batch"))) {
            result = 108;
            return "";
        }
        const uint64_t batch = 1000 + static_cast<uint64_t>(getpid());
        std::ofstream(path("batch")) << batch;
        return num(1, batch);
    }
    if (method == "Cloud.ClientBeginFileUpload#1") {
        note("file " + in.t(6) + " platforms " + std::to_string(in.u(7)) + " time " + std::to_string(in.u(5)));
        static int begun = 0;
        if (mode() == "refuse_first" && ++begun == 1) {
            result = 2;
            return "";
        }
        static int puts = 0;
        const std::string put = "/put/" + std::to_string(puts++);
        std::string sha;
        for (unsigned char c : in.t(4)) {
            static const char* d = "0123456789abcdef";
            sha += d[c >> 4];
            sha += d[c & 15];
        }
        const std::lock_guard<std::mutex> lock(g_uploads_mu);
        g_uploads[put] = {in.t(6), sha, "", in.u(5)};
        return str(2, str(1, "fake") + str(2, put) + num(3, std::getenv("FAKE_TLS") ? 1 : 0) + num(4, 4) +
                          str(5, str(1, "x-ms-blob-type") + str(2, "BlockBlob")) +
                          str(5, str(1, "Content-Type") + str(2, "application/octet-stream")) + num(6, 0) +
                          num(7, in.u(2)));
    }
    if (method == "Cloud.ClientCommitFileUpload#1") {
        const std::lock_guard<std::mutex> lock(g_uploads_mu);
        for (auto u = g_uploads.begin(); u != g_uploads.end(); ++u) {
            const Upload up = u->second;
            if (up.name != in.t(4) || !in.u(1) || sha1_hex(up.data) != up.sha || in.t(3) != raw_sha(up.sha)) continue;
            g_uploads.erase(u);
            const auto all = listing();
            const auto it = all.find(fold(up.name));
            const fs::path p = auto_dir() / (it == all.end() ? up.name : it->second);
            fs::create_directories(p.parent_path());
            std::ofstream(p, std::ios::binary | std::ios::trunc) << up.data;
            const struct timespec times[2] = {{static_cast<time_t>(up.time), 0}, {static_cast<time_t>(up.time), 0}};
            ::utimensat(AT_FDCWD, p.c_str(), times, 0);
            note("commit " + up.name);
            if (mode() == "kill_after_commit" && ++g_commits == 1) _exit(9);
            return num(1, 1);
        }
        note("commit failed " + in.t(4));
        return num(1, 0);
    }
    if (method == "Cloud.ClientDeleteFile#1") {  // in an open batch, which named it among its deletions
        note("delete " + in.t(2) + " explicit " + std::to_string(in.u(3)));
        const auto all = listing();
        const auto it = all.find(fold(in.t(2)));
        if (mode() == "refuse_delete" || it == all.end() || read_all(path("batch")) != std::to_string(in.u(4))) {
            result = 2;
            return "";
        }
        fs::remove(auto_dir() / it->second);
        return "";
    }
    if (method == "Cloud.CompleteAppUploadBatchBlocking#1") {
        note("complete " + std::to_string(in.u(3)));
        if (read_all(path("batch")) != std::to_string(in.u(2))) result = 9;  // no such batch open, as Steam answers
        else fs::remove(path("batch"));
        return "";
    }
    result = 9;
    return "";
}

using Clock = std::chrono::steady_clock;
struct Pending {
    std::string answer;
    int32_t result;
    Clock::time_point at;  // answered from then on
};
std::map<uint64_t, Pending> g_calls;
uint64_t g_next = 1;
uint64_t um_send(void*, const char* method, const void* body, uint32_t size, uint64_t) {
    const Inside inside;
    if (mode() == "complete_lost" && std::strcmp(method, "Cloud.CompleteAppUploadBatchBlocking#1") == 0) {
        note("complete lost");
        return 0;
    }
    Pending p;
    p.answer = handle(method, parse(std::string(static_cast<const char*>(body), size)), p.result);
    const char* slow = std::getenv("FAKE_SLOW");
    p.at = Clock::now() + std::chrono::milliseconds(slow ? std::atoi(slow) : 0);
    g_calls[g_next] = p;
    return g_next++;
}
bool um_info(void*, uint64_t h, uint32_t* size, int32_t* result) {
    const Inside inside;
    const auto it = g_calls.find(h);
    if (it == g_calls.end() || Clock::now() < it->second.at) return false;
    *size = static_cast<uint32_t>(it->second.answer.size());
    *result = it->second.result;
    return true;
}
bool um_data(void*, uint64_t h, void* out, uint32_t size, bool release) {
    const Inside inside;
    const auto it = g_calls.find(h);
    if (it == g_calls.end()) return false;
    std::memcpy(out, it->second.answer.data(), std::min<size_t>(size, it->second.answer.size()));
    if (release) g_calls.erase(it);
    return true;
}
bool um_release(void*, uint64_t h) {
    const Inside inside;
    return g_calls.erase(h) > 0;
}

struct Request {
    int method;
    std::string url, body, answer;
    int status = 0;
};
std::map<uint32_t, Request> g_requests;
uint32_t g_next_request = 1;
uint32_t http_create(void*, int method, const char* url) {
    const Inside inside;
    g_requests[g_next_request] = {method, url, "", "", 0};
    return g_next_request++;
}
bool http_stall(void*, uint32_t, uint32_t seconds) {
    std::ofstream(path("stall"), std::ios::trunc) << seconds << "\n";
    return true;
}
bool http_header(void*, uint32_t, const char*, const char*) { return true; }
bool http_send(void*, uint32_t h, uint64_t* call) {
    *call = h;
    return g_requests.count(h) > 0;
}
bool http_body_size(void*, uint32_t h, uint32_t* size) {
    *size = static_cast<uint32_t>(g_requests[h].answer.size());
    return true;
}
bool http_body(void*, uint32_t h, void* out, uint32_t size) {
    std::memcpy(out, g_requests[h].answer.data(), std::min<size_t>(size, g_requests[h].answer.size()));
    return true;
}
bool http_release(void*, uint32_t h) {
    const Inside inside;
    return g_requests.erase(h) > 0;
}
bool http_raw(void*, uint32_t h, const char*, const void* body, uint32_t size) {
    g_requests[h].body.assign(static_cast<const char*>(body), size);
    return true;
}

bool user_logged_on(void*) { return mode() != "offline"; }
uint64_t user_id(void*) {
    const char* a = std::getenv("FAKE_ACCOUNT");
    return 76561197960265728ull + (a ? std::strtoull(a, nullptr, 10) : 1);
}

// GetAppData: the value and its length with the terminator; 0, and nothing written, for a key the app does not have.
int32_t apps_data(void*, uint32_t app, const char* key, char* out, int32_t size) {
    static const std::map<std::string, std::string> values = [] {
        std::map<std::string, std::string> all;
        std::ifstream f(std::getenv("FAKE_RULES"));
        for (std::string line; std::getline(f, line);) {
            if (line.empty() || line[0] == '#') continue;
            size_t at = line.find('|');
            const std::string entry = line.substr(0, at);
            while (at != std::string::npos) {
                const size_t next = line.find('|', at + 1), eq = line.find('=', at);
                all[entry + "/" + line.substr(at + 1, eq - at - 1)] = line.substr(eq + 1, next - eq - 1);
                at = next;
            }
        }
        return all;
    }();
    const auto it = values.find(std::to_string(app) + "/" + key);
    if (it == values.end() || static_cast<int32_t>(it->second.size()) >= size) return 0;
    std::memcpy(out, it->second.c_str(), it->second.size() + 1);
    return static_cast<int32_t>(it->second.size()) + 1;
}

void* rs_vt[32] = {};
struct { void** vt; } rs{rs_vt};
void* um_vt[8] = {};
struct { void** vt; } um{um_vt};
void* http_vt[32] = {};
struct { void** vt; } http{http_vt};
void* user_vt[8] = {};
struct { void** vt; } user{user_vt};
void* apps_vt[1] = {};
struct { void** vt; } apps{apps_vt};

int32_t c_pipe(void*) { return 1; }
bool c_release_pipe(void*, int32_t) { return true; }
int32_t c_user(void*, int32_t) { return mode() == "no_user" ? 0 : 1; }
void c_release_user(void*, int32_t, int32_t) {}
void* c_rs(void*, int32_t, int32_t, const char*) { return &rs; }
void* c_steam_user(void*, int32_t, int32_t, const char*) { return &user; }
void* c_generic(void*, int32_t, int32_t, const char* version) {
    if (std::strcmp(version, "STEAMUNIFIEDMESSAGES_INTERFACE_VERSION001") == 0) return &um;
    if (std::strcmp(version, "STEAMHTTP_INTERFACE_VERSION003") == 0) return &http;
    if (std::strcmp(version, "STEAMAPPS_INTERFACE_VERSION001") == 0) return &apps;
    if (std::strcmp(version, "STEAMREMOTESTORAGE_INTERFACE_VERSION016") == 0) return &rs;
    return nullptr;
}
void* c_vt[32] = {};
struct { void** vt; } client{c_vt};
}  // namespace

extern "C" void* CreateInterface(const char*, int* rc) {
    rs_vt[0] = (void*)rs_write; rs_vt[1] = (void*)rs_read; rs_vt[13] = (void*)rs_exists; rs_vt[15] = (void*)rs_size;
    rs_vt[18] = (void*)rs_count;
    rs_vt[20] = (void*)rs_quota; rs_vt[21] = (void*)rs_on; rs_vt[22] = (void*)rs_on;
    um_vt[0] = (void*)um_send; um_vt[1] = (void*)um_info; um_vt[2] = (void*)um_data; um_vt[3] = (void*)um_release;
    http_vt[0] = (void*)http_create; http_vt[2] = (void*)http_stall; http_vt[3] = (void*)http_header;
    http_vt[5] = (void*)http_send; http_vt[11] = (void*)http_body_size; http_vt[12] = (void*)http_body;
    http_vt[14] = (void*)http_release; http_vt[16] = (void*)http_raw;
    user_vt[1] = (void*)user_logged_on;
    user_vt[2] = (void*)user_id;
    apps_vt[0] = (void*)apps_data;
    c_vt[0] = (void*)c_pipe; c_vt[1] = (void*)c_release_pipe; c_vt[2] = (void*)c_user; c_vt[4] = (void*)c_release_user;
    c_vt[5] = (void*)c_steam_user; c_vt[12] = (void*)c_generic; c_vt[17] = (void*)c_rs;
    if (rc) *rc = 0;
    return &client;
}

// What the server does with a request; false: it does not answer.
static bool serve(Request& r) {
    const std::string get = site() + "/get/", put = site() + "/put/";
    if (r.url.rfind(get, 0) == 0 && r.method == 1) {
        const fs::path p = auto_dir() / r.url.substr(get.size());
        r.status = mode() == "get_fail" || !fs::exists(p) ? 500 : 200;
        if (r.status == 200) r.answer = read_all(p);
        static std::atomic<int> gets{0};
        if ((mode() == "corrupt" || (mode() == "corrupt_second" && ++gets == 2)) && !r.answer.empty()) r.answer[0] ^= 1;
    } else if (r.url.rfind(put, 0) == 0 && r.method == 4) {
        if (mode() == "stop_in_wait") {
            static std::atomic<bool> stopped{false};
            if (!stopped.exchange(true)) raise(SIGUSR1);  // cloud_driver.cpp
            return false;
        }
        const std::lock_guard<std::mutex> lock(g_uploads_mu);
        const auto up = g_uploads.find(r.url.substr(site().size()));
        r.status = up == g_uploads.end() ? 404 : 201;
        if (mode() == "stop_in_put") raise(SIGUSR1);  // Steam's Stop during the upload (cloud_driver.cpp)
        if (up != g_uploads.end()) up->second.data = r.body;
    } else {
        r.status = 400;
    }
    return true;
}

// The same request from a phone's own HTTP stack (steam_cloud_driver.cpp), on any thread.
extern "C" bool FakeRequest(int method, const char* url, const char* body, size_t size, int* status, std::string* answer) {
    Request r{method, url, std::string(body, size), "", 0};
    if (!serve(r)) return false;
    *status = r.status;
    *answer = r.answer;
    return true;
}

// The HTTP request is done when its result is asked for: HTTPRequestCompleted_t, packed to 4.
extern "C" bool Steam_GetAPICallResult(int32_t, uint64_t call, void* out, int size, int id, bool* failed) {
    const Inside inside;
    const auto it = g_requests.find(static_cast<uint32_t>(call));
    if (it == g_requests.end() || id != 2101 || size < 24) return false;
    Request& r = it->second;
    if (!serve(r)) return false;
    uint8_t* b = static_cast<uint8_t*>(out);
    std::memset(b, 0, 24);
    std::memcpy(b, &it->first, 4);
    b[12] = 1;
    std::memcpy(b + 16, &r.status, 4);
    const auto n = static_cast<uint32_t>(r.answer.size());
    std::memcpy(b + 20, &n, 4);
    *failed = false;
    return true;
}
extern "C" bool Steam_BGetCallback(int32_t, void*) {
    const Inside inside;
    return false;
}
extern "C" bool Steam_FreeLastCallback(int32_t) { return true; }
