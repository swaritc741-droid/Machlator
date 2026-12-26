#pragma once

// Secure Transport (Security.framework's SSLContext): TLS for a program that owns its socket. The program gives two
// callbacks that move bytes over its connection; SSLHandshake / SSLRead / SSLWrite do the rest and answer
// errSSLWouldBlock when a callback would. libcurl's build for macOS uses it (Baldur's Gate 3's online services).
//
// The cryptography is the host's (HostTlsFns, host_net.hpp): on Android the phone's own TLS and trusted authorities. This
// file is what lies between: records read one at a time and never a byte more than the record needs (the callback of a
// blocking socket waits for all that is asked of it), output kept until the socket takes it, Apple's states and codes.
//
// As on macOS, one context belongs to one thread at a time.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "host_net.hpp"

namespace machlator::frameworks::tls {

// OSStatus values of SecureTransport.h.
enum : int32_t {
    kNoErr = 0,
    kErrParam = -50,
    kErrBadRequest = -909,
    kErrProtocol = -9800,
    kErrWouldBlock = -9803,
    kErrClosedGraceful = -9805,
    kErrClosedAbort = -9806,
    kErrChainInvalid = -9807,
    kErrClosedNoNotify = -9816,
    kErrPeerHandshakeFail = -9824,
    kErrIllegalParam = -9830,
    kErrPeerAuthCompleted = -9841,
};

// SSLSessionState.
enum : int { kIdle = 0, kHandshake = 1, kConnected = 2, kClosed = 3, kAborted = 4 };

// SSLProtocol (0 = not a stream protocol this file knows) <-> the version on the wire.
uint16_t wire_version(int ssl_protocol);
int ssl_protocol(uint16_t wire);

using ReadFn = int32_t (*)(const void* connection, void* data, size_t* length);
using WriteFn = int32_t (*)(const void* connection, const void* data, size_t* length);

class Session {
public:
    Session(bool client, bool stream) : client_(client), stream_(stream) {}
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Before the handshake.
    HostTlsOptions options;
    bool break_on_server_auth = false;  // SSLHandshake stops with errSSLPeerAuthCompleted: the program checks the chain
    bool verify = true;                 // false: the program switched the check off (SSLSetEnableCertVerify)
    const void* connection = nullptr;
    void set_io(ReadFn read, WriteFn write) {
        read_ = read;
        write_ = write;
    }

    int32_t handshake();
    // As SSLRead / SSLWrite: what was moved is in `done` whatever the answer is. A write answered with errSSLWouldBlock
    // and done == n has taken all of the data; a write of 0 bytes sends what is left of it.
    int32_t read(void* data, size_t n, size_t& done);
    int32_t write(const void* data, size_t n, size_t& done);
    int32_t close();
    void abort(int32_t why);

    int state() const { return state_; }
    size_t buffered() const { return in_.size() - in_pos_; }  // decrypted and not yet read
    const HostTlsPeer& peer() const { return peer_; }         // empty until the server's certificate came
    const std::string& note() const { return note_; }         // what the certificate check said, or why it failed

private:
    int32_t open();
    int32_t step(HostTlsOp op, const void* data, size_t n);
    int32_t flush();
    int32_t receive_record();
    int32_t failed(int32_t code);

    const bool client_, stream_;
    ReadFn read_ = nullptr;
    WriteFn write_ = nullptr;
    const HostTlsFns* host_ = nullptr;
    uint64_t id_ = 0;
    int state_ = kIdle;
    bool secured_ = false;      // the host's handshake is complete
    bool auth_told_ = false;    // errSSLPeerAuthCompleted was answered
    bool peer_closed_ = false;  // the server's close_notify came
    int32_t error_ = 0;         // why the session is over
    std::vector<uint8_t> record_;            // the record being received, its header first
    std::vector<uint8_t> out_, in_;          // to the socket; decrypted
    size_t out_pos_ = 0, in_pos_ = 0;
    HostTlsPeer peer_;
    std::string note_;
};

}  // namespace machlator::frameworks::tls
