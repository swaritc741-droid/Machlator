// Part of frameworks_core.cpp, after frameworks_net.inl (its certificates and trust objects): Secure Transport's functions
// of Security.framework over tls::Session (secure_transport.cpp).
//
// Why (Baldur's Gate 3, log machlator_20261222_174436): the game's own libcurl is built with Secure Transport. Until
// 0.5.78 all of it was a stub whose SSLHandshake answered errSSLClosedAbort, so every HTTPS connection of such a program
// ended right after its TCP connect.
//
// A Mac's Secure Transport speaks TLS up to 1.2, and so does this one. The list of ciphers a program makes is not applied:
// the phone's TLS offers its own, all of them current ones. A client certificate is not sent.

namespace {

struct SecSslObj : objc::ObjcObject {
    tls::Session s;
    uint8_t versions = 0;  // SSLSetProtocolVersionEnabled: bit 0 = TLS 1.0, 1 = 1.1, 2 = 1.2
    uint32_t session_options = 0;
    SecSslObj(bool client, bool stream) : s(client, stream) {}
};
objc::ObjcClass* g_cls_sec_ssl = nullptr;

SecSslObj* ssl_of(const void* p) { return as_sec<SecSslObj>(p, g_cls_sec_ssl); }

constexpr uint16_t kSslCiphers[] = {0xC02C, 0xC02B, 0xC030, 0xC02F, 0xCCA9, 0xCCA8, 0xC00A,
                                    0xC009, 0xC014, 0xC013, 0x009D, 0x009C, 0x0035, 0x002F};
constexpr size_t kSslCipherCount = sizeof(kSslCiphers) / sizeof(kSslCiphers[0]);

void* ssl_create(void*, int side, int type) {
    return objc::make_object<SecSslObj>(g_cls_sec_ssl, side == 1 /* kSSLClientSide */, type == 0 /* kSSLStreamType */);
}
int32_t ssl_new(uint8_t server, void** out) {
    if (!out) return tls::kErrParam;
    *out = ssl_create(nullptr, server ? 0 : 1, 0);
    return 0;
}
int32_t ssl_dispose(void* ctx) {
    if (!ssl_of(ctx)) return tls::kErrParam;
    objc::release_object(static_cast<objc::ObjcObject*>(ctx));
    return 0;
}

// The outcome of a handshake, the first times for each server.
void ssl_log(const SecSslObj* c, int32_t rc) {
    const auto& s = c->s;
    const std::string host = s.options.host.empty() ? "(no name given)" : s.options.host;
    if (rc == 0 || rc == tls::kErrPeerAuthCompleted) {
        const auto& p = s.peer();
        if (!net_log_first("tls " + host + (rc ? " auth" : " ok"))) return;
        MLR_LOGI(kNetTag, "Secure Transport: %s: TLS 1.%d, cipher 0x%04x%s%s, %zu certificate(s), %s", host.c_str(),
                 p.version >= 0x0301 ? p.version - 0x0301 : 0, p.cipher, p.alpn.empty() ? "" : ", ", p.alpn.c_str(), p.chain.size(),
                 rc ? "to be checked by the program" : !s.verify ? "NOT checked: the program switched the check off"
                    : s.break_on_server_auth ? "accepted by the program" : ("trusted: " + s.note()).c_str());
    } else if (net_log_first("tls " + host + " failed " + s.note())) {
        MLR_LOGW(kNetTag, "Secure Transport: %s: handshake failed (%d): %s", host.c_str(), rc,
                 s.note().empty() ? "no reason given" : s.note().c_str());
    }
}

int32_t ssl_handshake(void* ctx) {
    auto* c = ssl_of(ctx);
    if (!c) return tls::kErrParam;
    const int before = c->s.state();
    const int32_t rc = c->s.handshake();
    if (rc != tls::kErrWouldBlock && (before == tls::kIdle || before == tls::kHandshake)) ssl_log(c, rc);
    return rc;
}
// Both begin the handshake themselves when the program did not.
int32_t ssl_read(void* ctx, void* data, size_t n, size_t* processed) {
    size_t done = 0;
    auto* c = ssl_of(ctx);
    int32_t rc = c && (data || !n) ? 0 : tls::kErrParam;
    if (!rc && c->s.state() < tls::kConnected) rc = ssl_handshake(ctx);
    if (!rc) rc = c->s.read(data, n, done);
    if (processed) *processed = done;
    return rc;
}
int32_t ssl_write(void* ctx, const void* data, size_t n, size_t* processed) {
    size_t done = 0;
    auto* c = ssl_of(ctx);
    int32_t rc = c && (data || !n) ? 0 : tls::kErrParam;
    if (!rc && c->s.state() < tls::kConnected) rc = ssl_handshake(ctx);
    if (!rc) rc = c->s.write(data, n, done);
    if (processed) *processed = done;
    return rc;
}

int32_t ssl_set_min(void* ctx, int protocol) {
    auto* c = ssl_of(ctx);
    const uint16_t v = tls::wire_version(protocol);
    if (!c || !v) return tls::kErrParam;
    if (v > 0x0303) return tls::kErrIllegalParam;
    c->s.options.min_version = v;
    return 0;
}
int32_t ssl_set_max(void* ctx, int protocol) {
    auto* c = ssl_of(ctx);
    const uint16_t v = tls::wire_version(protocol);
    if (!c || !v) return tls::kErrParam;
    c->s.options.max_version = std::min<uint16_t>(v, 0x0303);
    return 0;
}
int32_t ssl_set_version_enabled(void* ctx, int protocol, uint8_t on) {
    auto* c = ssl_of(ctx);
    if (!c) return tls::kErrParam;
    const uint16_t v = tls::wire_version(protocol);
    const uint8_t bits = protocol == 6 /* kSSLProtocolAll */ ? 7u : v >= 0x0301 && v <= 0x0303 ? 1u << (v - 0x0301) : 0u;
    c->versions = static_cast<uint8_t>(on ? c->versions | bits : c->versions & ~bits);
    if (c->versions) {
        c->s.options.min_version = static_cast<uint16_t>(0x0301 + std::countr_zero(c->versions));
        c->s.options.max_version = static_cast<uint16_t>(0x0300 + std::bit_width(c->versions));
    }
    return 0;
}

int32_t ssl_set_option(void* ctx, int option, uint8_t on) {
    auto* c = ssl_of(ctx);
    if (!c || option < 0 || option > 31) return tls::kErrParam;
    c->session_options = on ? c->session_options | 1u << option : c->session_options & ~(1u << option);
    if (option == 0) c->s.break_on_server_auth = on != 0;  // kSSLSessionOptionBreakOnServerAuth
    return 0;
}
int32_t ssl_get_option(void* ctx, int option, uint8_t* on) {
    auto* c = ssl_of(ctx);
    if (!c || !on || option < 0 || option > 31) return tls::kErrParam;
    *on = c->session_options >> option & 1u;
    return 0;
}

int32_t ssl_set_peer_name(void* ctx, const char* name, size_t n) {
    auto* c = ssl_of(ctx);
    if (!c || (n && !name)) return tls::kErrParam;
    c->s.options.host.assign(name ? name : "", name ? ::strnlen(name, n) : 0);
    return 0;
}
int32_t ssl_get_peer_name_length(void* ctx, size_t* n) {
    auto* c = ssl_of(ctx);
    if (!c || !n) return tls::kErrParam;
    *n = c->s.options.host.size();
    return 0;
}
int32_t ssl_get_peer_name(void* ctx, char* name, size_t* n) {
    auto* c = ssl_of(ctx);
    if (!c || !name || !n) return tls::kErrParam;
    const std::string& h = c->s.options.host;
    if (*n < h.size()) return tls::kErrParam;
    std::memcpy(name, h.data(), h.size());
    *n = h.size();
    return 0;
}

int32_t ssl_set_alpn(void* ctx, const void* names) {
    auto* c = ssl_of(ctx);
    if (!c || !names || cf_kind_of(names) != CfKind::kArray) return tls::kErrParam;
    c->s.options.alpn.clear();
    const Readable<CFArrayObj> list(names);
    for (void* it : list->items) c->s.options.alpn.push_back(cf_string_utf8(it));
    return 0;
}
int32_t ssl_copy_alpn(void* ctx, void** names) {
    auto* c = ssl_of(ctx);
    if (!c || !names) return tls::kErrParam;
    auto* a = new_array();
    const std::string& chosen = c->s.peer().alpn;
    if (!chosen.empty()) a->items.push_back(make_nsstring(chosen));
    make_owning_array(a);  // retains each item: drop the reference made here
    for (void* v : a->items) objc::release_object(static_cast<objc::ObjcObject*>(v));
    *names = a;
    return 0;
}

int32_t ssl_supported_ciphers(void* ctx, uint16_t* list, size_t* n) {
    if (!ssl_of(ctx) || !list || !n) return tls::kErrParam;
    if (*n < kSslCipherCount) return tls::kErrParam;
    std::copy(std::begin(kSslCiphers), std::end(kSslCiphers), list);
    *n = kSslCipherCount;
    return 0;
}

// The server's certificates as SecCertificate objects (+1 each).
std::vector<SecCertObj*> ssl_chain(const SecSslObj* c) {
    std::vector<SecCertObj*> out;
    for (const auto& der : c->s.peer().chain) {
        auto* cert = objc::make_object<SecCertObj>(g_cls_sec_cert);
        cert->der = der;
        out.push_back(cert);
    }
    return out;
}
int32_t ssl_copy_trust(void* ctx, void** out) {
    auto* c = ssl_of(ctx);
    if (!c || !out) return tls::kErrParam;
    *out = nullptr;
    if (c->s.peer().chain.empty()) return tls::kErrBadRequest;
    auto* t = objc::make_object<SecTrustObj>(g_cls_sec_trust);
    t->certs = ssl_chain(c);
    t->ssl = true;
    t->host = c->s.options.host;
    *out = t;
    return 0;
}
int32_t ssl_copy_certificates(void* ctx, void** out) {
    auto* c = ssl_of(ctx);
    if (!c || !out) return tls::kErrParam;
    *out = nullptr;
    if (c->s.peer().chain.empty()) return tls::kErrBadRequest;
    auto* a = new_array();
    for (auto* cert : ssl_chain(c)) a->items.push_back(cert);
    make_owning_array(a);  // retains each item: drop the reference made here
    for (void* v : a->items) objc::release_object(static_cast<objc::ObjcObject*>(v));
    *out = a;
    return 0;
}
int32_t ssl_set_trusted_roots(void* ctx, const void* roots, uint8_t replace) {
    auto* c = ssl_of(ctx);
    if (!c) return tls::kErrParam;
    if (replace) c->s.options.anchors.clear();
    for (auto* r : sec_list<SecCertObj>(roots, g_cls_sec_cert)) c->s.options.anchors.push_back(r->der);
    c->s.options.anchors_only = replace != 0;
    return 0;
}

void register_secure_transport(loader::SymbolResolver& resolver, objc::ObjcClass* nsobj) {
    g_cls_sec_ssl = objc::register_class("MlrSecSSLContext", nsobj);
    auto reg = [&](const char* name, auto fn) {
        resolver.register_host_library_symbol("Security", name, ::machlator::x86::host_fn(fn));
    };
    reg("_SSLCreateContext", &ssl_create);
    reg("_SSLNewContext", &ssl_new);
    reg("_SSLDisposeContext", &ssl_dispose);
    reg("_SSLContextGetTypeID", +[]() -> unsigned long { return 301u; });
    reg("_SSLHandshake", &ssl_handshake);
    reg("_SSLRead", &ssl_read);
    reg("_SSLWrite", &ssl_write);
    reg("_SSLClose", +[](void* ctx) -> int32_t {
        auto* c = ssl_of(ctx);
        return c ? c->s.close() : tls::kErrParam;
    });
    reg("_SSLSetError", +[](void* ctx, int32_t why) -> int32_t {
        auto* c = ssl_of(ctx);
        if (!c) return tls::kErrParam;
        c->s.abort(why);
        return 0;
    });
    reg("_SSLSetIOFuncs", +[](void* ctx, tls::ReadFn read, tls::WriteFn write) -> int32_t {
        auto* c = ssl_of(ctx);
        if (!c) return tls::kErrParam;
        c->s.set_io(read, write);
        return 0;
    });
    reg("_SSLSetConnection", +[](void* ctx, const void* connection) -> int32_t {
        auto* c = ssl_of(ctx);
        if (!c) return tls::kErrParam;
        c->s.connection = connection;
        return 0;
    });
    reg("_SSLGetConnection", +[](void* ctx, const void** connection) -> int32_t {
        auto* c = ssl_of(ctx);
        if (!c || !connection) return tls::kErrParam;
        *connection = c->s.connection;
        return 0;
    });
    reg("_SSLSetPeerDomainName", &ssl_set_peer_name);
    reg("_SSLGetPeerDomainNameLength", &ssl_get_peer_name_length);
    reg("_SSLGetPeerDomainName", &ssl_get_peer_name);
    reg("_SSLSetPeerID", +[](void*, const void*, size_t) -> int32_t { return 0; });  // names a session to resume: none is
    reg("_SSLSetProtocolVersionMin", &ssl_set_min);
    reg("_SSLSetProtocolVersionMax", &ssl_set_max);
    reg("_SSLGetProtocolVersionMin", +[](void* ctx, int* protocol) -> int32_t {
        auto* c = ssl_of(ctx);
        if (!c || !protocol) return tls::kErrParam;
        *protocol = tls::ssl_protocol(c->s.options.min_version);
        return 0;
    });
    reg("_SSLGetProtocolVersionMax", +[](void* ctx, int* protocol) -> int32_t {
        auto* c = ssl_of(ctx);
        if (!c || !protocol) return tls::kErrParam;
        *protocol = tls::ssl_protocol(c->s.options.max_version);
        return 0;
    });
    reg("_SSLSetProtocolVersionEnabled", &ssl_set_version_enabled);
    reg("_SSLSetSessionOption", &ssl_set_option);
    reg("_SSLGetSessionOption", &ssl_get_option);
    reg("_SSLSetEnableCertVerify", +[](void* ctx, uint8_t on) -> int32_t {
        auto* c = ssl_of(ctx);
        if (!c) return tls::kErrParam;
        c->s.verify = on != 0;
        return 0;
    });
    // Looser checks a program may ask for (an unknown authority, an expired certificate): not granted.
    for (const char* name : {"_SSLSetAllowsAnyRoot", "_SSLSetAllowsExpiredCerts", "_SSLSetAllowsExpiredRoots"}) {
        reg(name, +[](void*, uint8_t) -> int32_t { return 0; });
    }
    reg("_SSLSetTrustedRoots", &ssl_set_trusted_roots);
    // The names of the authorities a server takes a client's certificate from: none is sent, so none are told.
    reg("_SSLCopyDistinguishedNames", +[](void* ctx, void** names) -> int32_t {
        if (!ssl_of(ctx) || !names) return tls::kErrParam;
        *names = nullptr;
        return 0;
    });
    // Of a server's side only: whether it asks its clients for a certificate, and from whom.
    reg("_SSLSetClientSideAuthenticate", +[](void* ctx, int) -> int32_t { return ssl_of(ctx) ? 0 : tls::kErrParam; });
    reg("_SSLSetCertificateAuthorities", +[](void* ctx, const void*, uint8_t) -> int32_t { return ssl_of(ctx) ? 0 : tls::kErrParam; });
    reg("_SSLSetCertificate", +[](void*, const void* certs) -> int32_t {
        if (certs && net_log_first("tls client certificate")) {
            MLR_LOGW(kNetTag, "Secure Transport: the program gave a client certificate: not sent");
        }
        return 0;
    });
    reg("_SSLSetALPNProtocols", &ssl_set_alpn);
    reg("_SSLCopyALPNProtocols", &ssl_copy_alpn);
    for (const char* name : {"_SSLGetNumberSupportedCiphers", "_SSLGetNumberEnabledCiphers"}) {
        reg(name, +[](void* ctx, size_t* n) -> int32_t {
            if (!ssl_of(ctx) || !n) return tls::kErrParam;
            *n = kSslCipherCount;
            return 0;
        });
    }
    reg("_SSLGetSupportedCiphers", &ssl_supported_ciphers);
    reg("_SSLGetEnabledCiphers", &ssl_supported_ciphers);
    reg("_SSLSetEnabledCiphers", +[](void* ctx, const uint16_t*, size_t) -> int32_t {
        return ssl_of(ctx) ? 0 : tls::kErrParam;
    });
    reg("_SSLGetSessionState", +[](void* ctx, int* state) -> int32_t {
        auto* c = ssl_of(ctx);
        if (!c || !state) return tls::kErrParam;
        *state = c->s.state();
        return 0;
    });
    reg("_SSLGetNegotiatedCipher", +[](void* ctx, uint16_t* cipher) -> int32_t {
        auto* c = ssl_of(ctx);
        if (!c || !cipher) return tls::kErrParam;
        *cipher = c->s.peer().cipher;
        return 0;
    });
    reg("_SSLGetNegotiatedProtocolVersion", +[](void* ctx, int* protocol) -> int32_t {
        auto* c = ssl_of(ctx);
        if (!c || !protocol) return tls::kErrParam;
        *protocol = tls::ssl_protocol(c->s.peer().version);
        return 0;
    });
    reg("_SSLGetBufferedReadSize", +[](void* ctx, size_t* n) -> int32_t {
        auto* c = ssl_of(ctx);
        if (!c || !n) return tls::kErrParam;
        *n = c->s.buffered();
        return 0;
    });
    reg("_SSLCopyPeerTrust", &ssl_copy_trust);
    reg("_SSLCopyPeerCertificates", &ssl_copy_certificates);
    reg("_SSLGetClientCertificateState", +[](void* ctx, int* state) -> int32_t {
        if (!ssl_of(ctx) || !state) return tls::kErrParam;
        *state = 0;  // kSSLClientCertNone
        return 0;
    });
}

}  // namespace
