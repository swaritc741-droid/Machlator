#include "secure_transport.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>

namespace machlator::frameworks {

namespace {
std::atomic<const HostTlsFns*> g_host_tls{nullptr};
}

void set_host_tls(const HostTlsFns* fns) { g_host_tls.store(fns, std::memory_order_release); }
const HostTlsFns* host_tls() { return g_host_tls.load(std::memory_order_acquire); }

namespace tls {

namespace {
constexpr size_t kHeader = 5;                     // type, version, length
constexpr size_t kMaxFragment = (16u << 10) + 2048;  // RFC 5246, 6.2.3
}  // namespace

uint16_t wire_version(int ssl_protocol) {
    switch (ssl_protocol) {
        case 2: return 0x0300;   // kSSLProtocol3
        case 4: return 0x0301;   // kTLSProtocol1
        case 7: return 0x0302;   // kTLSProtocol11
        case 8: return 0x0303;   // kTLSProtocol12
        case 10: return 0x0304;  // kTLSProtocol13
        case 999: return 0x0304; // kTLSProtocolMaxSupported
        default: return 0;
    }
}

int ssl_protocol(uint16_t wire) {
    switch (wire) {
        case 0x0300: return 2;
        case 0x0301: return 4;
        case 0x0302: return 7;
        case 0x0303: return 8;
        case 0x0304: return 10;
        default: return 0;
    }
}

Session::~Session() {
    if (id_) host_->close(id_);
}

int32_t Session::failed(int32_t code) {
    error_ = code;
    state_ = code == kErrClosedGraceful || code == kErrClosedNoNotify ? kClosed : kAborted;
    return code;
}

int32_t Session::open() {
    if (!read_ || !write_) return kErrParam;
    if (!client_ || !stream_) {
        note_ = client_ ? "datagram TLS is not supported" : "the server's side of TLS is not supported";
        return failed(kErrProtocol);
    }
    host_ = host_tls();
    if (!host_) {
        note_ = "the launcher gave this runtime no TLS";
        return failed(kErrClosedAbort);
    }
    options.check_trust = verify && !break_on_server_auth;
    id_ = host_->open(options, note_);
    if (!id_) return failed(kErrProtocol);
    state_ = kHandshake;
    return step(HostTlsOp::kHandshake, nullptr, 0);
}

// One step of the host's session. An error here is final; an alert it wants to send is tried once.
int32_t Session::step(HostTlsOp op, const void* data, size_t n) {
    HostTlsStep r;
    host_->step(id_, op, static_cast<const uint8_t*>(data), n, r);
    out_.insert(out_.end(), r.to_net.begin(), r.to_net.end());
    in_.insert(in_.end(), r.plain.begin(), r.plain.end());
    if (!r.message.empty()) note_ = r.message;
    if (r.connected && !secured_) {
        secured_ = true;
        host_->peer(id_, peer_);
    }
    switch (r.status) {
        case HostTlsStatus::kOk: return kNoErr;
        case HostTlsStatus::kPeerClosed: peer_closed_ = true; return kNoErr;
        case HostTlsStatus::kNotTrusted: {
            host_->peer(id_, peer_);
            (void)flush();
            return failed(kErrChainInvalid);
        }
        case HostTlsStatus::kFailed: break;
    }
    (void)flush();
    return failed(secured_ ? kErrProtocol : kErrPeerHandshakeFail);
}

int32_t Session::flush() {
    while (out_pos_ < out_.size()) {
        const size_t want = out_.size() - out_pos_;
        size_t n = want;
        const int32_t rc = write_(connection, out_.data() + out_pos_, &n);
        out_pos_ += std::min(n, want);
        if (rc != kNoErr) return rc;
        if (n == 0) return kErrWouldBlock;  // nothing taken and no reason given: not a loop to stay in
    }
    out_.clear();
    out_pos_ = 0;
    return kNoErr;
}

// Reads what is missing of one record and hands the whole record to the host. A record that came in part stays in
// record_ for the next call.
int32_t Session::receive_record() {
    for (;;) {
        size_t whole = kHeader;
        if (record_.size() >= kHeader) {
            const size_t fragment = static_cast<size_t>(record_[3]) << 8 | record_[4];
            if (record_[0] < 20 || record_[0] > 24 || record_[1] != 3 || fragment > kMaxFragment) {
                note_ = "the server's answer is not TLS";
                return failed(kErrProtocol);
            }
            whole += fragment;
            if (record_.size() == whole) break;
        }
        const size_t have = record_.size(), want = whole - have;
        record_.resize(whole);
        size_t n = want;
        const int32_t rc = read_(connection, record_.data() + have, &n);
        n = std::min(n, want);
        record_.resize(have + n);
        if (rc != kNoErr) return rc;
        if (n == 0) return kErrWouldBlock;
    }
    std::vector<uint8_t> record;
    record.swap(record_);
    return step(HostTlsOp::kReceived, record.data(), record.size());
}

int32_t Session::handshake() {
    if (state_ == kConnected) return kNoErr;
    if (state_ == kClosed || state_ == kAborted) return error_ ? error_ : kErrClosedGraceful;
    if (state_ == kIdle) {
        if (const int32_t rc = open()) return rc;
    }
    for (;;) {
        int32_t rc = flush();
        if (rc == kErrWouldBlock) return rc;
        if (rc == kNoErr) {
            if (secured_) break;
            if (peer_closed_) return failed(kErrClosedAbort);
            rc = receive_record();
            if (rc == kErrWouldBlock) return rc;
            if (rc == kNoErr) continue;
        }
        if (error_) return error_;
        if (note_.empty()) note_ = "the connection ended during the handshake";
        return failed(kErrClosedAbort);
    }
    if (break_on_server_auth && !auth_told_) {
        // The keys are there, and nothing of the program's is sent before it has seen the chain and calls again.
        auth_told_ = true;
        return kErrPeerAuthCompleted;
    }
    state_ = kConnected;
    return kNoErr;
}

int32_t Session::read(void* data, size_t n, size_t& done) {
    done = 0;
    if (state_ == kIdle || state_ == kHandshake) {
        if (const int32_t rc = handshake()) return rc;
    }
    if (n == 0) return kNoErr;
    for (;;) {
        if (const size_t ready = buffered()) {
            done = std::min(n, ready);
            std::memcpy(data, in_.data() + in_pos_, done);
            in_pos_ += done;
            if (in_pos_ == in_.size()) {
                in_.clear();
                in_pos_ = 0;
            }
            return kNoErr;
        }
        if (error_) return error_;
        if (state_ == kClosed || peer_closed_) return failed(kErrClosedGraceful);
        (void)flush();  // what the socket did not take before; the read decides what to answer
        const int32_t rc = receive_record();
        if (rc == kNoErr) continue;
        if (rc == kErrWouldBlock) return rc;
        if (error_) return error_;
        // The end of the connection between two records, without the server's close_notify: many servers do that.
        return failed(rc == kErrClosedGraceful && record_.empty() ? kErrClosedNoNotify : kErrClosedAbort);
    }
}

int32_t Session::write(const void* data, size_t n, size_t& done) {
    done = 0;
    if (state_ == kIdle || state_ == kHandshake) {
        if (const int32_t rc = handshake()) return rc;
    }
    if (error_) return error_;
    if (state_ == kClosed) return kErrClosedGraceful;
    int32_t rc = flush();
    if (rc == kNoErr && n) {
        if ((rc = step(HostTlsOp::kSend, data, n))) return rc;
        done = n;
        rc = flush();
    }
    if (rc == kNoErr || rc == kErrWouldBlock) return rc;
    return failed(rc);
}

int32_t Session::close() {
    if (id_) {
        if (secured_ && !error_) {
            HostTlsStep r;
            host_->step(id_, HostTlsOp::kClose, nullptr, 0, r);
            out_.insert(out_.end(), r.to_net.begin(), r.to_net.end());
            (void)flush();
        }
        host_->close(id_);
        id_ = 0;
    }
    if (state_ != kAborted) state_ = kClosed;
    if (!error_) error_ = kErrClosedGraceful;
    return kNoErr;
}

void Session::abort(int32_t why) {
    if (!error_) failed(why ? why : kErrClosedAbort);
    state_ = kAborted;
}

}  // namespace tls
}  // namespace machlator::frameworks
