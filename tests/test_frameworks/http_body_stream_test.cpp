// an NSURLRequest HTTPBodyStream that cannot be opened or read, or that holds more than the runtime's 64 MiB
// whole-body limit, marks the request as failed instead of leaving a partial or capped body to be sent. The runner
// extracts snapshot_request() and perform_host_request() from runtime/frameworks/frameworks_net.inl, so this program
// asks the production code itself; the objects below are only the Objective-C objects it asks through fw_msg.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace machlator::frameworks {

using HttpHeaders = std::vector<std::pair<std::string, std::string>>;

struct HostHttpRequest {
    std::string method = "GET";
    std::string url;
    HttpHeaders headers;
    std::vector<uint8_t> body;
    int timeout_ms = 60000;
    int body_error = 0;
    std::string body_error_message;
};

struct HostHttpResponse {
    int status = 0;
    std::string url;
    HttpHeaders headers;
    std::vector<uint8_t> body;
    int error = 0;
    std::string message;
};
using HostHttpFn = void (*)(const HostHttpRequest& req, HostHttpResponse& resp);
std::atomic<HostHttpFn> g_host_http{nullptr};

namespace net {
inline std::string url_for_log(const std::string& url) { return url; }
inline std::string url_host(const std::string&) { return "example.test"; }
}  // namespace net

constexpr const char* kNetTag = "MLR_NET";
constexpr const char* kEosTag = "MLR_EOS";
template <typename... A>
void test_log(const char*, A&&...) {}
#define MLR_LOGI(tag, ...) test_log((tag), __VA_ARGS__)
#define MLR_LOGW(tag, ...) test_log((tag), __VA_ARGS__)

enum class CfKind { kOther, kDictionary };
struct CFDictObj {
    std::map<std::string, void*> kv;
};
template <typename T>
class Readable {
public:
    explicit Readable(const void* obj) : obj_(static_cast<const T*>(obj)) {}
    const T* operator->() const { return obj_; }

private:
    const T* obj_;
};
inline bool cf_key_is_string(const std::string& k) { return k.empty() || static_cast<unsigned char>(k[0]) > 5; }

struct FakeObj {
    virtual ~FakeObj() = default;
};
struct FakeString : FakeObj {
    explicit FakeString(std::string s) : text(std::move(s)) {}
    std::string text;
};
struct FakeData : FakeObj {
    explicit FakeData(std::vector<uint8_t> b) : bytes(std::move(b)) {}
    std::vector<uint8_t> bytes;
};
struct FakeDict : FakeObj {
    CFDictObj obj;
};
struct FakeStream : FakeObj {
    enum class Mode { kData, kOpenError, kReadError };

    explicit FakeStream(uint64_t bytes, Mode mode = Mode::kData, uint64_t fail_after = 0)
        : remaining(bytes), fail_after(fail_after), mode(mode) {}

    uint64_t remaining = 0;
    uint64_t pos = 0;
    uint64_t fail_after = 0;
    Mode mode = Mode::kData;
    int64_t status = 0;  // NSStreamStatus: 0 not open, 2 open, 5 at end, 6 closed, 7 error
    int open_calls = 0;
    int close_calls = 0;
    int read_calls = 0;
    uint64_t largest_request = 0;

    void open() {
        ++open_calls;
        status = mode == Mode::kOpenError ? 7 : 2;
    }
    void close() {
        ++close_calls;
        status = 6;
    }
    int64_t read(uint8_t* out, uint64_t max) {
        ++read_calls;
        largest_request = std::max(largest_request, max);
        if (status != 2 && status != 5) return -1;
        if (mode == Mode::kReadError && pos >= fail_after) {
            status = 7;
            return -1;
        }
        const uint64_t n = std::min(max, remaining);
        if (out && n) std::memset(out, 0x5a, static_cast<size_t>(n));
        pos += n;
        remaining -= n;
        if (n == 0) status = 5;
        return static_cast<int64_t>(n);
    }
};
struct FakeRequest : FakeObj {
    void* url = nullptr;
    void* method = nullptr;
    double timeout = 10.0;
    void* headers = nullptr;
    void* body = nullptr;
    void* stream = nullptr;
};

template <typename T>
T* as(const void* p) {
    return dynamic_cast<T*>(const_cast<FakeObj*>(static_cast<const FakeObj*>(p)));
}

CfKind cf_kind_of(const void* p) {
    return as<FakeDict>(p) ? CfKind::kDictionary : CfKind::kOther;
}
std::string cf_string_utf8(const void* p) {
    if (auto* s = as<FakeString>(p)) return s->text;
    return {};
}

template <typename R = void*, typename... A>
R fw_msg(const void* obj, const char* sel, A... args) {
    const std::string s(sel);
    if constexpr (std::is_same_v<R, void>) {
        if (auto* stream = as<FakeStream>(obj)) {
            if (s == "open") stream->open();
            else if (s == "close") stream->close();
        }
        return;
    } else if constexpr (std::is_same_v<R, void*>) {
        if (auto* req = as<FakeRequest>(obj)) {
            if (s == "URL") return req->url;
            if (s == "HTTPMethod") return req->method;
            if (s == "allHTTPHeaderFields") return req->headers;
            if (s == "HTTPBody") return req->body;
            if (s == "HTTPBodyStream") return req->stream;
        }
        return nullptr;
    } else if constexpr (std::is_same_v<R, const void*>) {
        if (auto* data = as<FakeData>(obj); data && s == "bytes") return data->bytes.data();
        return nullptr;
    } else if constexpr (std::is_same_v<R, uint64_t>) {
        if (auto* data = as<FakeData>(obj); data && s == "length") return data->bytes.size();
        return 0;
    } else if constexpr (std::is_same_v<R, int64_t>) {
        if (auto* stream = as<FakeStream>(obj)) {
            if (s == "streamStatus") return stream->status;
            if constexpr (sizeof...(A) == 2) {
                if (s == "read:maxLength:") {
                    const std::tuple<A...> a(args...);
                    return stream->read(static_cast<uint8_t*>(std::get<0>(a)), static_cast<uint64_t>(std::get<1>(a)));
                }
            }
        }
        return 0;
    } else if constexpr (std::is_same_v<R, double>) {
        if (auto* req = as<FakeRequest>(obj); req && s == "timeoutInterval") return req->timeout;
        return 0.0;
    } else if constexpr (std::is_same_v<R, bool>) {
        return false;
    } else {
        return R{};
    }
}

#include "snapshot_request.inc"

}  // namespace machlator::frameworks

namespace {

using machlator::frameworks::FakeRequest;
using machlator::frameworks::FakeStream;
using machlator::frameworks::FakeString;

int g_checks = 0;
int g_failed = 0;
std::atomic<int> g_host_calls{0};

void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

struct Objects {
    FakeString url{"https://example.test/upload"};
    FakeString method{"POST"};
    FakeRequest req;
    Objects() {
        req.url = &url;
        req.method = &method;
    }
};

machlator::frameworks::HostHttpRequest snapshot_with_stream(FakeStream& stream) {
    Objects o;
    o.req.stream = &stream;
    return machlator::frameworks::snapshot_request(&o.req);
}

void good_stream(uint64_t bytes, const char* what) {
    FakeStream stream(bytes);
    const auto r = snapshot_with_stream(stream);
    check(r.body_error == 0, (std::string(what) + ": no stream error").c_str());
    check(r.body.size() == bytes, (std::string(what) + ": the whole body is read").c_str());
    check(stream.open_calls == 1 && stream.close_calls == 1, (std::string(what) + ": opened and closed once").c_str());
}

}  // namespace

int main() {
    constexpr uint64_t kMax = 64ull << 20;

    good_stream(11, "a short stream");
    good_stream(0, "an empty stream");
    good_stream(kMax, "exactly 64 MiB");

    {
        FakeStream stream(11, FakeStream::Mode::kOpenError);
        const auto r = snapshot_with_stream(stream);
        check(r.body_error == -1021, "a stream that fails to open is a request-body-stream error");
        check(r.body.empty(), "a stream that fails to open leaves no body to send");
        check(stream.close_calls == 1, "a stream that fails to open is closed");
    }
    {
        FakeStream stream(100, FakeStream::Mode::kReadError, 17);
        const auto r = snapshot_with_stream(stream);
        check(r.body_error == -1021, "a read failure is a request-body-stream error");
        check(r.body.empty(), "a read failure leaves no partial body to send");
    }
    {
        FakeStream stream(kMax + 1);
        const auto r = snapshot_with_stream(stream);
        check(r.body_error == -1103, "a stream over 64 MiB is a data-length error");
        check(r.body.empty(), "a stream over 64 MiB leaves no capped body to send");
    }

    {
        using machlator::frameworks::HostHttpRequest;
        using machlator::frameworks::HostHttpResponse;
        machlator::frameworks::g_host_http.store(+[](const HostHttpRequest&, HostHttpResponse& out) {
            out.status = 200;
            ++g_host_calls;
        });
        HostHttpRequest good;
        good.url = "https://example.test/upload";
        HostHttpResponse good_resp;
        machlator::frameworks::perform_host_request(good, good_resp);
        check(g_host_calls.load() == 1, "a request without a body-stream error reaches the host");

        HostHttpRequest bad = good;
        bad.body_error = -1021;
        bad.body_error_message = "the request body stream could not be read";
        HostHttpResponse bad_resp;
        machlator::frameworks::perform_host_request(bad, bad_resp);
        check(g_host_calls.load() == 1, "a body-stream error is answered without calling the host");
        check(bad_resp.error == -1021 && bad_resp.message == bad.body_error_message,
              "the body-stream error is the request's error");
    }

    std::printf("http body stream: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
