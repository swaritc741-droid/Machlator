// Linux host network provider for runtime/frameworks/host_net.hpp:
//  - HTTP(S) requests (NSURLConnection / NSURLSession / libcurl shim) via the system's libcurl.so.4 (dlopen'd)
//  - X.509 certificate chain verification (SecTrust) via the system's libcrypto.so.3 (dlopen'd)
//
// Parallels android-app/.../HostNet.kt + jni_bridge.cpp. Neither library is linked at build time so the cross
// container needs no curl/OpenSSL dev packages and the binary runs on any Linux distro shipping them.
#include "host_net.hpp"

#include <arpa/inet.h>
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "frameworks/host_net.hpp"

namespace machlator::linux_host {
namespace {

using frameworks::HostHttpRequest;
using frameworks::HostHttpResponse;
using frameworks::HostTrustQuery;

constexpr size_t kMaxBody = 256u << 20;  // matches Android HostNet.kt

// --- libcurl ABI constants (stable across libcurl 7.x / 8.x, verified against libcurl 8.18.0 on aarch64) ------------
constexpr long kCurlGlobalDefault = 3;
constexpr int kCurlOptWriteData = 10001;
constexpr int kCurlOptUrl = 10002;
constexpr int kCurlOptErrorBuffer = 10010;
constexpr int kCurlOptPostFields = 10015;
constexpr int kCurlOptHttpHeader = 10023;
constexpr int kCurlOptHeaderData = 10029;
constexpr int kCurlOptCustomRequest = 10036;
constexpr int kCurlOptNoProgress = 43;
constexpr int kCurlOptNoBody = 44;
constexpr int kCurlOptFollowLocation = 52;
constexpr int kCurlOptXferInfoData = 10057;
constexpr int kCurlOptSslVerifyPeer = 64;
constexpr int kCurlOptMaxRedirs = 68;
constexpr int kCurlOptSslVerifyHost = 81;
constexpr int kCurlOptNoSignal = 99;
constexpr int kCurlOptAcceptEncoding = 10102;
constexpr int kCurlOptTimeoutMs = 155;
constexpr int kCurlOptConnectTimeoutMs = 156;
constexpr int kCurlOptWriteFunction = 20011;
constexpr int kCurlOptHeaderFunction = 20079;
constexpr int kCurlOptXferInfoFunction = 20219;
constexpr int kCurlOptPostFieldSizeLarge = 30120;
constexpr int kCurlOptProtocolsStr = 10318;
constexpr int kCurlOptRedirProtocolsStr = 10319;

constexpr int kCurlInfoEffectiveUrl = 0x100001;
constexpr int kCurlInfoResponseCode = 0x200002;

struct CurlSlist;

struct CurlApi {
    int (*global_init)(long) = nullptr;
    void* (*easy_init)() = nullptr;
    void (*easy_cleanup)(void*) = nullptr;
    int (*easy_setopt)(void*, int, ...) = nullptr;
    int (*easy_perform)(void*) = nullptr;
    int (*easy_getinfo)(void*, int, ...) = nullptr;
    const char* (*easy_strerror)(int) = nullptr;
    CurlSlist* (*slist_append)(CurlSlist*, const char*) = nullptr;
    void (*slist_free_all)(CurlSlist*) = nullptr;
    bool ok = false;
};

const CurlApi& curl_api() {
    static CurlApi c;
    static std::once_flag once;
    std::call_once(once, [] {
        void* lib = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
        if (!lib) lib = dlopen("libcurl-gnutls.so.4", RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            std::fprintf(stderr, "machlator net: libcurl.so.4 not found (%s); HTTP disabled\n", dlerror());
            return;
        }
        bool all = true;
        auto sym = [&](auto& slot, const char* name) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(dlsym(lib, name));
            if (!slot) {
                std::fprintf(stderr, "machlator net: libcurl has no %s; HTTP disabled\n", name);
                all = false;
            }
        };
        sym(c.global_init, "curl_global_init");
        sym(c.easy_init, "curl_easy_init");
        sym(c.easy_cleanup, "curl_easy_cleanup");
        sym(c.easy_setopt, "curl_easy_setopt");
        sym(c.easy_perform, "curl_easy_perform");
        sym(c.easy_getinfo, "curl_easy_getinfo");
        sym(c.easy_strerror, "curl_easy_strerror");
        sym(c.slist_append, "curl_slist_append");
        sym(c.slist_free_all, "curl_slist_free_all");
        if (all && c.global_init(kCurlGlobalDefault) == 0) c.ok = true;
    });
    return c;
}

bool ascii_ieq(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    }
    return true;
}

bool starts_with_ci(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && ascii_ieq(s.substr(0, prefix.size()), prefix);
}

bool is_client_managed_header(std::string_view name) {
    return ascii_ieq(name, "accept-encoding") || ascii_ieq(name, "content-length") ||
           ascii_ieq(name, "connection") || ascii_ieq(name, "host") || ascii_ieq(name, "transfer-encoding");
}

int nsurl_error_of_curl(int code) {
    switch (code) {
        case 0: return 0;
        case 1: return -1002;   // CURLE_UNSUPPORTED_PROTOCOL
        case 3: return -1000;   // CURLE_URL_MALFORMAT
        case 6: return -1003;   // CURLE_COULDNT_RESOLVE_HOST
        case 7: return -1004;   // CURLE_COULDNT_CONNECT
        case 28: return -1001;  // CURLE_OPERATION_TIMEDOUT
        case 35: return -1200;  // CURLE_SSL_CONNECT_ERROR
        case 47: return -1007;  // CURLE_TOO_MANY_REDIRECTS
        case 51:
        case 60:
        case 77:
        case 90:
        case 91: return -1202;  // certificate verification failed
        case 58: return -1200;  // CURLE_SSL_CERTPROBLEM
        default: return -1005;
    }
}

struct WriteCtx {
    HostHttpResponse* resp = nullptr;
    bool overflow = false;
};

size_t on_curl_write(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* ctx = static_cast<WriteCtx*>(ud);
    const size_t n = size * nmemb;
    if (!ctx || !ctx->resp || n == 0) return n;
    if (ctx->resp->body.size() + n > kMaxBody) {
        ctx->overflow = true;
        return 0;  // aborts transfer with CURLE_WRITE_ERROR
    }
    const auto* b = reinterpret_cast<const uint8_t*>(ptr);
    ctx->resp->body.insert(ctx->resp->body.end(), b, b + n);
    return n;
}

size_t on_curl_header(char* ptr, size_t size, size_t nmemb, void* ud) {
    auto* resp = static_cast<HostHttpResponse*>(ud);
    const size_t n = size * nmemb;
    if (!resp || n == 0) return n;
    std::string_view line(ptr, n);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    if (line.empty()) return n;
    if (starts_with_ci(line, "HTTP/")) {
        resp->headers.clear();
        return n;
    }
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos || colon == 0) return n;
    std::string_view name = line.substr(0, colon);
    std::string_view val = line.substr(colon + 1);
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
    while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.remove_suffix(1);
    resp->headers.emplace_back(std::string(name), std::string(val));
    return n;
}

int on_curl_xferinfo(void* ud, int64_t dltotal, int64_t dlnow, int64_t, int64_t) {
    if (auto* prog = static_cast<frameworks::HostHttpProgress*>(ud)) {
        prog->expected.store(dltotal > 0 ? dltotal : -1, std::memory_order_relaxed);
        prog->received.store(dlnow, std::memory_order_relaxed);
    }
    return 0;
}

// --- linux_host_http ------------------------------------------------------------------------------------------------
void linux_host_http(const HostHttpRequest& req, HostHttpResponse& resp) {
    const CurlApi& c = curl_api();
    if (!c.ok) {
        resp.error = -1009;
        resp.message = "libcurl.so.4 is not available";
        return;
    }
    if (!starts_with_ci(req.url, "https://") && !starts_with_ci(req.url, "http://")) {
        resp.error = -1002;
        resp.message = "not an http(s) URL";
        return;
    }
    void* easy = c.easy_init();
    if (!easy) {
        resp.error = -1009;
        resp.message = "curl_easy_init failed";
        return;
    }

    std::string method = req.method.empty() ? "GET" : req.method;
    for (char& ch : method) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));

    char errbuf[256] = {};
    WriteCtx wctx{&resp, false};
    const long timeout = std::clamp<long>(req.timeout_ms, 1000, 600000);

    c.easy_setopt(easy, kCurlOptUrl, req.url.c_str());
    c.easy_setopt(easy, kCurlOptNoSignal, 1L);
    c.easy_setopt(easy, kCurlOptErrorBuffer, errbuf);
    c.easy_setopt(easy, kCurlOptTimeoutMs, timeout);
    c.easy_setopt(easy, kCurlOptConnectTimeoutMs, timeout);
    c.easy_setopt(easy, kCurlOptFollowLocation, req.follow_redirects ? 1L : 0L);
    c.easy_setopt(easy, kCurlOptMaxRedirs, 20L);
    c.easy_setopt(easy, kCurlOptSslVerifyPeer, 1L);
    c.easy_setopt(easy, kCurlOptSslVerifyHost, 2L);
    c.easy_setopt(easy, kCurlOptAcceptEncoding, "");
    c.easy_setopt(easy, kCurlOptProtocolsStr, "http,https");
    c.easy_setopt(easy, kCurlOptRedirProtocolsStr, "http,https");
    c.easy_setopt(easy, kCurlOptWriteFunction, reinterpret_cast<void*>(&on_curl_write));
    c.easy_setopt(easy, kCurlOptWriteData, static_cast<void*>(&wctx));
    c.easy_setopt(easy, kCurlOptHeaderFunction, reinterpret_cast<void*>(&on_curl_header));
    c.easy_setopt(easy, kCurlOptHeaderData, static_cast<void*>(&resp));

    if (req.progress) {
        req.progress->received.store(0, std::memory_order_relaxed);
        req.progress->expected.store(-1, std::memory_order_relaxed);
        c.easy_setopt(easy, kCurlOptNoProgress, 0L);
        c.easy_setopt(easy, kCurlOptXferInfoFunction, reinterpret_cast<void*>(&on_curl_xferinfo));
        c.easy_setopt(easy, kCurlOptXferInfoData, static_cast<void*>(req.progress.get()));
    } else {
        c.easy_setopt(easy, kCurlOptNoProgress, 1L);
    }

    if (method == "HEAD") {
        c.easy_setopt(easy, kCurlOptNoBody, 1L);
    } else if (method != "GET") {
        // Not for POST, which the body's option makes: a method named here is sent again after a redirect too, and a 302 or
        // 303 asks for a GET there.
        if (method != "POST") c.easy_setopt(easy, kCurlOptCustomRequest, method.c_str());
        if (!req.body.empty() || method == "POST" || method == "PUT" || method == "PATCH") {
            static const char kEmpty = 0;
            const void* data = req.body.empty() ? static_cast<const void*>(&kEmpty)
                                                : static_cast<const void*>(req.body.data());
            c.easy_setopt(easy, kCurlOptPostFields, data);
            c.easy_setopt(easy, kCurlOptPostFieldSizeLarge, static_cast<int64_t>(req.body.size()));
        }
    }

    CurlSlist* hdrs = nullptr;
    hdrs = c.slist_append(hdrs, "Expect:");
    for (const auto& [k, v] : req.headers) {
        if (k.empty() || is_client_managed_header(k)) continue;
        std::string line = v.empty() ? (k + ";") : (k + ": " + v);
        hdrs = c.slist_append(hdrs, line.c_str());
    }
    if (hdrs) c.easy_setopt(easy, kCurlOptHttpHeader, hdrs);

    const int rc = c.easy_perform(easy);
    if (rc != 0) {
        if (wctx.overflow) {
            resp.error = -1005;
            resp.message = "the response is larger than 256 MiB";
        } else {
            resp.error = nsurl_error_of_curl(rc);
            resp.message = errbuf[0] ? std::string(errbuf)
                                     : (c.easy_strerror ? std::string(c.easy_strerror(rc)) : "curl error");
        }
    } else {
        long status = 0;
        const char* eff = nullptr;
        c.easy_getinfo(easy, kCurlInfoResponseCode, &status);
        c.easy_getinfo(easy, kCurlInfoEffectiveUrl, &eff);
        resp.status = static_cast<int>(status);
        resp.url = (eff && *eff) ? std::string(eff) : req.url;
        resp.error = 0;
        // libcurl decompresses Content-Encoding (gzip/deflate/br) automatically because CURLOPT_ACCEPT_ENCODING is "",
        // but still forwards the wire Content-Encoding and compressed Content-Length headers. Strip Content-Encoding
        // and update Content-Length to the decompressed body size (for non-HEAD), matching Foundation / HostNet.kt.
        bool had_ce = false;
        std::erase_if(resp.headers, [&](const auto& h) {
            if (ascii_ieq(h.first, "content-encoding")) {
                had_ce = true;
                return true;
            }
            return false;
        });
        if (had_ce && method != "HEAD") {
            std::erase_if(resp.headers, [&](const auto& h) { return ascii_ieq(h.first, "content-length"); });
            resp.headers.emplace_back("Content-Length", std::to_string(resp.body.size()));
        }
        if (req.progress) {
            req.progress->received.store(static_cast<int64_t>(resp.body.size()), std::memory_order_relaxed);
        }
    }

    if (hdrs) c.slist_free_all(hdrs);
    c.easy_cleanup(easy);
}

// --- OpenSSL libcrypto for SecTrust X.509 chain verification ---------------------------------------------------------
struct CryptoApi {
    void* (*d2i_x509)(void**, const unsigned char**, long) = nullptr;
    void (*x509_free)(void*) = nullptr;
    void* (*store_new)() = nullptr;
    void (*store_free)(void*) = nullptr;
    int (*store_set_default_paths)(void*) = nullptr;
    int (*store_load_locations)(void*, const char*, const char*) = nullptr;
    int (*store_add_cert)(void*, void*) = nullptr;
    void* (*ctx_new)() = nullptr;
    void (*ctx_free)(void*) = nullptr;
    int (*ctx_init)(void*, void*, void*, void*) = nullptr;
    void* (*ctx_get0_param)(void*) = nullptr;
    int (*param_set1_host)(void*, const char*, size_t) = nullptr;
    int (*param_set1_ip_asc)(void*, const char*) = nullptr;
    int (*verify_cert)(void*) = nullptr;
    int (*ctx_get_error)(void*) = nullptr;
    const char* (*verify_error_string)(long) = nullptr;
    void* (*ctx_get0_chain)(void*) = nullptr;
    void* (*sk_new_null)() = nullptr;
    int (*sk_push)(void*, const void*) = nullptr;
    void (*sk_free)(void*) = nullptr;
    int (*sk_num)(const void*) = nullptr;
    void* (*sk_value)(const void*, int) = nullptr;
    void* (*get_subject_name)(const void*) = nullptr;
    void* (*get_issuer_name)(const void*) = nullptr;
    char* (*name_oneline)(const void*, char*, int) = nullptr;
    bool ok = false;
};

const CryptoApi& crypto_api() {
    static CryptoApi k;
    static std::once_flag once;
    std::call_once(once, [] {
        void* lib = dlopen("libcrypto.so.3", RTLD_NOW | RTLD_LOCAL);
        if (!lib) lib = dlopen("libcrypto.so.1.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib) {
            std::fprintf(stderr, "machlator net: libcrypto.so.3 not found (%s); SecTrust disabled\n", dlerror());
            return;
        }
        bool all = true;
        auto sym = [&](auto& slot, const char* name) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(dlsym(lib, name));
            if (!slot) {
                std::fprintf(stderr, "machlator net: libcrypto has no %s; SecTrust disabled\n", name);
                all = false;
            }
        };
        sym(k.d2i_x509, "d2i_X509");
        sym(k.x509_free, "X509_free");
        sym(k.store_new, "X509_STORE_new");
        sym(k.store_free, "X509_STORE_free");
        sym(k.store_set_default_paths, "X509_STORE_set_default_paths");
        sym(k.store_load_locations, "X509_STORE_load_locations");
        sym(k.store_add_cert, "X509_STORE_add_cert");
        sym(k.ctx_new, "X509_STORE_CTX_new");
        sym(k.ctx_free, "X509_STORE_CTX_free");
        sym(k.ctx_init, "X509_STORE_CTX_init");
        sym(k.ctx_get0_param, "X509_STORE_CTX_get0_param");
        sym(k.param_set1_host, "X509_VERIFY_PARAM_set1_host");
        sym(k.param_set1_ip_asc, "X509_VERIFY_PARAM_set1_ip_asc");
        sym(k.verify_cert, "X509_verify_cert");
        sym(k.ctx_get_error, "X509_STORE_CTX_get_error");
        sym(k.verify_error_string, "X509_verify_cert_error_string");
        sym(k.ctx_get0_chain, "X509_STORE_CTX_get0_chain");
        sym(k.sk_new_null, "OPENSSL_sk_new_null");
        sym(k.sk_push, "OPENSSL_sk_push");
        sym(k.sk_free, "OPENSSL_sk_free");
        sym(k.sk_num, "OPENSSL_sk_num");
        sym(k.sk_value, "OPENSSL_sk_value");
        sym(k.get_subject_name, "X509_get_subject_name");
        sym(k.get_issuer_name, "X509_get_issuer_name");
        sym(k.name_oneline, "X509_NAME_oneline");
        k.ok = all;
    });
    return k;
}

// --- linux_host_trust -----------------------------------------------------------------------------------------------
bool is_ip_literal(const std::string& host) {
    struct in_addr a4{};
    struct in6_addr a6{};
    return inet_pton(AF_INET, host.c_str(), &a4) == 1 || inet_pton(AF_INET6, host.c_str(), &a6) == 1;
}

std::string x509_name_str(const CryptoApi& k, const void* name) {
    if (!name) return "?";
    char buf[256] = {};
    char* p = k.name_oneline(name, buf, sizeof(buf));
    return p ? std::string(p) : std::string("?");
}

bool linux_host_trust(const HostTrustQuery& q, std::string& why) {
    const CryptoApi& k = crypto_api();
    if (!k.ok) {
        why = "libcrypto.so.3 is not available";
        return false;
    }
    if (q.chain.empty()) {
        why = "no certificates";
        return false;
    }

    std::vector<void*> parsed_chain;
    std::vector<void*> parsed_anchors;
    void* untrusted = nullptr;
    void* store = nullptr;
    void* ctx = nullptr;
    auto cleanup = [&] {
        if (ctx) k.ctx_free(ctx);
        if (store) k.store_free(store);
        if (untrusted) k.sk_free(untrusted);
        for (void* x : parsed_chain) k.x509_free(x);
        for (void* x : parsed_anchors) k.x509_free(x);
    };

    for (const auto& der : q.chain) {
        if (der.empty()) continue;
        const unsigned char* p = der.data();
        void* x = k.d2i_x509(nullptr, &p, static_cast<long>(der.size()));
        if (!x) {
            why = "malformed X.509 certificate in chain";
            cleanup();
            return false;
        }
        parsed_chain.push_back(x);
    }
    if (parsed_chain.empty()) {
        why = "no certificates";
        cleanup();
        return false;
    }
    for (const auto& der : q.anchors) {
        if (der.empty()) continue;
        const unsigned char* p = der.data();
        if (void* x = k.d2i_x509(nullptr, &p, static_cast<long>(der.size()))) {
            parsed_anchors.push_back(x);
        }
    }

    store = k.store_new();
    if (!store) {
        why = "X509_STORE_new failed";
        cleanup();
        return false;
    }
    if (!q.anchors_only || parsed_anchors.empty()) {
        if (k.store_set_default_paths(store) != 1) {
            for (const char* ca : {"/etc/ssl/certs/ca-certificates.crt", "/etc/ssl/certs/ca-bundle.crt",
                                   "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/cert.pem"}) {
                if (k.store_load_locations(store, ca, nullptr) == 1) break;
            }
        }
    }
    for (void* a : parsed_anchors) k.store_add_cert(store, a);

    untrusted = k.sk_new_null();
    for (size_t i = 1; i < parsed_chain.size(); ++i) k.sk_push(untrusted, parsed_chain[i]);

    ctx = k.ctx_new();
    if (!ctx || k.ctx_init(ctx, store, parsed_chain[0], untrusted) != 1) {
        why = "X509_STORE_CTX_init failed";
        cleanup();
        return false;
    }

    if (!q.host.empty()) {
        void* param = k.ctx_get0_param(ctx);
        const int set_rc = is_ip_literal(q.host)
                               ? k.param_set1_ip_asc(param, q.host.c_str())
                               : k.param_set1_host(param, q.host.c_str(), q.host.size());
        if (set_rc != 1) {
            why = "invalid host name: " + q.host;
            cleanup();
            return false;
        }
    }

    if (k.verify_cert(ctx) != 1) {
        const int err = k.ctx_get_error(ctx);
        const char* msg = k.verify_error_string(err);
        why = msg ? std::string(msg) : ("X509 verify error " + std::to_string(err));
        cleanup();
        return false;
    }

    const std::string subj = x509_name_str(k, k.get_subject_name(parsed_chain[0]));
    const std::string iss = x509_name_str(k, k.get_issuer_name(parsed_chain[0]));
    std::string root = "?";
    int nchain = 0;
    if (void* verified = k.ctx_get0_chain(ctx)) {
        nchain = k.sk_num(verified);
        if (nchain > 0) {
            if (void* top = k.sk_value(verified, nchain - 1)) root = x509_name_str(k, k.get_subject_name(top));
        }
    }
    why = subj + " | issued by " + iss + " | root " + root + " (" + std::to_string(nchain) + " in the verified path)";
    cleanup();
    return true;
}

}  // namespace

void init_host_net() {
    const bool have_http = curl_api().ok;
    const bool have_trust = crypto_api().ok;
    frameworks::set_host_net(have_http ? &linux_host_http : nullptr, have_trust ? &linux_host_trust : nullptr);
}

}  // namespace machlator::linux_host
