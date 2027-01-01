#pragma once

// The network the game reaches through Foundation and Security (frameworks_net.inl): NSURLConnection's HTTP(S)
// requests and the certificate checks of SecTrust go to the host's own network stack, which the launcher provides
// (android-app/.../HostNet.kt through jni_bridge.cpp): Android's HTTP client with the phone's TLS and its trusted
// certificate authorities. runtime/ itself has no TLS and does not know Android: without a provider every request
// fails as "not connected to the internet" and every certificate check as "not trusted".

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace machlator {
namespace loader {
class SymbolResolver;
}

namespace frameworks {

using HttpHeaders = std::vector<std::pair<std::string, std::string>>;

// How far the answer's body has come while the request runs: written by the host as it reads (from the request's
// thread), read by whoever waits for it. Counted from 0 for every answer (each answer of a redirect again).
struct HostHttpProgress {
    std::atomic<int64_t> received{0};
    std::atomic<int64_t> expected{-1};  // the body's length when the answer said it, else -1
};

struct HostHttpRequest {
    std::string method = "GET";
    std::string url;
    HttpHeaders headers;
    std::vector<uint8_t> body;
    int timeout_ms = 60000;       // the whole request, and its connection when connect_timeout_ms is 0
    int connect_timeout_ms = 0;   // only making the connection; 0: the same as timeout_ms
    bool follow_redirects = true;  // Foundation does; libcurl is told by its caller (curl_shims.cpp follows them itself)
    int body_error = 0;            // a client-side failure of the request's body stream; the host is not called
    std::string body_error_message;
    std::shared_ptr<HostHttpProgress> progress;  // optional: filled while the body is read
};

struct HostHttpResponse {
    int status = 0;         // the HTTP status when a response came
    std::string url;        // the final URL (after redirects)
    HttpHeaders headers;
    std::vector<uint8_t> body;
    int error = 0;          // 0 = a response came; else an NSURLError code (-1001 timed out, -1003 no host, ...)
    std::string message;    // why, in words, when error != 0
};

// Certificates of a chain (DER, the server's first), the host name to check it for ("" = any), the game's own
// anchors and whether only those anchors count. With anchors_only the list is the whole list, also when it is empty
// (then nothing is trusted); without it the system's roots count too. true = trusted; `why` says why not.
struct HostTrustQuery {
    std::vector<std::vector<uint8_t>> chain;
    std::string host;
    std::vector<std::vector<uint8_t>> anchors;
    bool anchors_only = false;
};

// A client's TLS session of the host for a program that owns its socket (Secure Transport, secure_transport.cpp). It has
// no socket: the caller carries the bytes both ways.
struct HostTlsOptions {
    std::string host;               // the name asked for and the name on the certificate; "" = neither
    std::vector<std::string> alpn;  // protocols offered, the preferred first
    uint16_t min_version = 0x0301, max_version = 0x0303;  // as on the wire
    bool check_trust = true;        // false: the caller looks at the chain (HostTlsPeer) before it sends anything
    std::vector<std::vector<uint8_t>> anchors;  // as in HostTrustQuery
    bool anchors_only = false;
};
enum class HostTlsOp { kHandshake = 0, kReceived = 1 /* one record */, kSend = 2 /* plain data */, kClose = 3 };
enum class HostTlsStatus { kOk = 0, kPeerClosed = 1, kNotTrusted = 2, kFailed = 3 };
struct HostTlsStep {
    HostTlsStatus status = HostTlsStatus::kFailed;
    bool connected = false;       // the handshake is complete
    std::vector<uint8_t> to_net;  // to be sent now, also after a failure (an alert)
    std::vector<uint8_t> plain;   // decrypted
    std::string message;          // what the certificate check said, or why the step failed
};
struct HostTlsPeer {
    uint16_t version = 0, cipher = 0;  // as on the wire
    std::string alpn;                  // "" = none agreed
    std::vector<std::vector<uint8_t>> chain;  // DER, the server's certificate first
};
struct HostTlsFns {
    uint64_t (*open)(const HostTlsOptions& options, std::string& why);  // 0 = no session, `why` says why
    void (*step)(uint64_t id, HostTlsOp op, const uint8_t* data, size_t n, HostTlsStep& result);
    void (*peer)(uint64_t id, HostTlsPeer& peer);
    void (*close)(uint64_t id);
};
// Set by the launcher before the game starts (nullptr = no TLS: every Secure Transport handshake fails).
void set_host_tls(const HostTlsFns* fns);
const HostTlsFns* host_tls();

using HostHttpFn = void (*)(const HostHttpRequest& req, HostHttpResponse& resp);
using HostTrustFn = bool (*)(const HostTrustQuery& q, std::string& why);

// One request on the calling thread, logged under MLR_NET (method, host and path only).
void host_http_request(const HostHttpRequest& req, HostHttpResponse& resp);

// Whether a host HTTP provider (Android's stack) is installed.
bool host_http_available();

// Set by the launcher before the game starts (nullptr = no provider).
void set_host_net(HostHttpFn http, HostTrustFn trust);

// NSURLConnection, NSHTTPURLResponse, SecCertificate / SecPolicy / SecTrust / SecKey of a server's chain and the
// keychain's generic passwords (kept in the game's home folder). Registered after the other framework shims: these
// replace their fallbacks of the same name.
void register_host_net_shims(loader::SymbolResolver& resolver);

}  // namespace frameworks
}  // namespace machlator
