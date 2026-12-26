// tls::Session (runtime/frameworks/secure_transport.cpp) with a made-up host: what lies between a program's socket
// callbacks and the phone's TLS. Its "encryption" is a record header in front of the plain bytes, so the test sees every
// byte. The socket gives and takes as little as each test says. Real TLS: tls_jni_test.cpp.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "frameworks/secure_transport.hpp"

using namespace machlator::frameworks;
using Bytes = std::vector<uint8_t>;

namespace {

Bytes record(uint8_t type, const std::string& body) {
    Bytes r{type, 3, 3, static_cast<uint8_t>(body.size() >> 8), static_cast<uint8_t>(body.size())};
    r.insert(r.end(), body.begin(), body.end());
    return r;
}

// ---- the host: "hello" -> waits for "server hello" -> "finished" -> waits for "server finished" -> connected
struct Host {
    int stage = 0, opened = 0, closed = 0, steps_after_close = 0;
    bool trusted = true, refuse_open = false;
    std::vector<size_t> received;  // sizes of the records given to it: always whole ones
    HostTlsOptions options;
} g_host;

uint64_t host_open(const HostTlsOptions& o, std::string& why) {
    if (g_host.refuse_open) {
        why = "no TLS version in common";
        return 0;
    }
    g_host.options = o;
    ++g_host.opened;
    return 7;
}
void put(Bytes& to, const Bytes& from) { to.insert(to.end(), from.begin(), from.end()); }
void host_step(uint64_t id, HostTlsOp op, const uint8_t* data, size_t n, HostTlsStep& r) {
    ASSERT_EQ(id, 7u);
    if (g_host.closed) ++g_host.steps_after_close;
    r.status = HostTlsStatus::kOk;
    r.connected = g_host.stage == 2;
    if (op == HostTlsOp::kHandshake) {
        r.to_net = record(22, "hello");
    } else if (op == HostTlsOp::kSend) {
        for (size_t at = 0; at < n; at += 1000) {
            put(r.to_net, record(23, std::string(reinterpret_cast<const char*>(data) + at, std::min<size_t>(1000, n - at))));
        }
    } else if (op == HostTlsOp::kClose) {
        r.to_net = record(21, "bye");
    } else {
        ASSERT_GE(n, 5u);
        ASSERT_EQ(n, 5u + (static_cast<size_t>(data[3]) << 8 | data[4]));
        g_host.received.push_back(n);
        const std::string body(reinterpret_cast<const char*>(data) + 5, n - 5);
        if (data[0] == 21) {
            if (body == "bye") {
                r.status = HostTlsStatus::kPeerClosed;
            } else {
                r.status = HostTlsStatus::kFailed;
                r.message = "alert: " + body;
            }
        } else if (body == "server hello") {
            if (g_host.options.check_trust && !g_host.trusted) {
                r.status = HostTlsStatus::kNotTrusted;
                r.message = "unknown authority";
                r.to_net = record(21, "bad certificate");
                return;
            }
            g_host.stage = 1;
            r.to_net = record(22, "finished");
        } else if (body == "server finished") {
            g_host.stage = 2;
            r.connected = true;
            r.message = "the leaf | the root";
        } else if (data[0] == 23) {
            r.plain.assign(body.begin(), body.end());
        }
    }
}
void host_peer(uint64_t, HostTlsPeer& p) {
    p.version = 0x0303;
    p.cipher = 0xC02F;
    p.chain = {{1, 2, 3}, {4, 5}};
}
void host_close(uint64_t) { ++g_host.closed; }
const HostTlsFns kHost{&host_open, &host_step, &host_peer, &host_close};

// ---- the socket
struct Socket {
    std::deque<uint8_t> incoming;
    Bytes sent;
    size_t read_at_most = SIZE_MAX, write_at_most = SIZE_MAX;
    bool block_every_other = false;  // as a non-blocking socket: nothing now, some the next time
    bool ended = false;              // the server closed the connection
    int32_t broken = 0;
    bool turn = false;
    size_t asked_too_much = 0;       // bytes asked for that no record needed (a blocking socket would hang)
    void give(const Bytes& b) { incoming.insert(incoming.end(), b.begin(), b.end()); }
};

int32_t sock_read(const void* c, void* data, size_t* n) {
    auto& s = *static_cast<Socket*>(const_cast<void*>(c));
    const size_t want = *n;
    *n = 0;
    if (s.broken) return s.broken;
    if (s.block_every_other && (s.turn = !s.turn)) return tls::kErrWouldBlock;
    const size_t k = std::min({want, s.incoming.size(), s.read_at_most});
    std::copy_n(s.incoming.begin(), k, static_cast<uint8_t*>(data));
    s.incoming.erase(s.incoming.begin(), s.incoming.begin() + static_cast<ptrdiff_t>(k));
    *n = k;
    if (k == want) return 0;
    if (s.incoming.empty() && s.ended) return tls::kErrClosedGraceful;
    if (s.incoming.empty() && k) s.asked_too_much += want - k;
    return tls::kErrWouldBlock;
}
int32_t sock_write(const void* c, const void* data, size_t* n) {
    auto& s = *static_cast<Socket*>(const_cast<void*>(c));
    const size_t want = *n;
    *n = 0;
    if (s.broken) return s.broken;
    if (s.block_every_other && (s.turn = !s.turn)) return tls::kErrWouldBlock;
    const size_t k = std::min(want, s.write_at_most);
    s.sent.insert(s.sent.end(), static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + k);
    *n = k;
    return k == want ? 0 : tls::kErrWouldBlock;
}

struct Tls : ::testing::Test {
    Socket net;
    tls::Session s{true, true};
    void SetUp() override {
        g_host = {};
        set_host_tls(&kHost);
        s.connection = &net;
        s.set_io(&sock_read, &sock_write);
        s.options.host = "example.com";
    }
    void server_answers() {
        net.give(record(22, "server hello"));
        net.give(record(22, "server finished"));
    }
    int32_t handshake(int most = 100000) {
        int32_t rc = tls::kErrWouldBlock;
        while (most-- && (rc = s.handshake()) == tls::kErrWouldBlock) {}
        return rc;
    }
    void connect() {
        server_answers();
        ASSERT_EQ(handshake(), 0);
        net.sent.clear();
    }
    int32_t read_all(std::string& out, size_t piece = 4096) {
        Bytes b(piece);
        for (int i = 0; i < 1000000; ++i) {
            size_t n = 0;
            const int32_t rc = s.read(b.data(), b.size(), n);
            out.append(reinterpret_cast<char*>(b.data()), n);
            if (rc && rc != tls::kErrWouldBlock) return rc;
            if (rc && net.incoming.empty() && !net.ended) return rc;
        }
        return 1;
    }
};

TEST_F(Tls, HandshakeWaitsForTheServer) {
    EXPECT_EQ(s.state(), tls::kIdle);
    EXPECT_EQ(s.handshake(), tls::kErrWouldBlock);
    EXPECT_EQ(s.state(), tls::kHandshake);
    EXPECT_EQ(net.sent, record(22, "hello"));
    EXPECT_EQ(s.handshake(), tls::kErrWouldBlock);
    EXPECT_EQ(net.sent, record(22, "hello")) << "sent once";
    server_answers();
    EXPECT_EQ(s.handshake(), 0);
    EXPECT_EQ(s.state(), tls::kConnected);
    Bytes both = record(22, "hello");
    put(both, record(22, "finished"));
    EXPECT_EQ(net.sent, both);
    EXPECT_EQ(s.peer().chain.size(), 2u);
    EXPECT_EQ(s.peer().cipher, 0xC02F);
    EXPECT_EQ(s.note(), "the leaf | the root");
    EXPECT_TRUE(g_host.options.check_trust);
    EXPECT_EQ(s.handshake(), 0) << "again: already connected";
    EXPECT_EQ(g_host.opened, 1);
}

TEST_F(Tls, OneByteAtATimeBothWays) {
    net.read_at_most = net.write_at_most = 1;
    net.block_every_other = true;
    server_answers();
    ASSERT_EQ(handshake(), 0);
    const std::string text(5000, 'x');
    size_t done = 0;
    int32_t rc = s.write(text.data(), text.size(), done);
    EXPECT_EQ(done, text.size());
    for (int i = 0; i < 100000 && rc == tls::kErrWouldBlock; ++i) {
        size_t none = 1;
        rc = s.write(nullptr, 0, none);
        EXPECT_EQ(none, 0u);
    }
    EXPECT_EQ(rc, 0);
    net.give(record(23, text));
    std::string got;
    EXPECT_EQ(read_all(got, 7), tls::kErrWouldBlock);
    EXPECT_EQ(got, text);
}

// curl keeps what it wrote when SSLWrite answers errSSLWouldBlock, and calls SSLWrite(NULL, 0) until it answers 0.
TEST_F(Tls, WriteTakesAllAndSendsTheRestLater) {
    connect();
    net.write_at_most = 10;
    std::string text;
    for (int i = 0; i < 3000; ++i) text += static_cast<char>('a' + i % 26);
    size_t done = 0;
    EXPECT_EQ(s.write(text.data(), text.size(), done), tls::kErrWouldBlock);
    EXPECT_EQ(done, text.size());
    EXPECT_EQ(net.sent.size(), 10u);
    int calls = 0;
    while (s.write(nullptr, 0, done) == tls::kErrWouldBlock) ASSERT_LT(++calls, 1000);
    std::string there;
    for (size_t at = 0; at + 5 <= net.sent.size();) {
        const size_t n = static_cast<size_t>(net.sent[at + 3]) << 8 | net.sent[at + 4];
        there.append(reinterpret_cast<char*>(&net.sent[at + 5]), n);
        at += 5 + n;
    }
    EXPECT_EQ(there, text) << "every byte once, in order";
}

// A program that writes on without waiting: what was taken before goes first; the new data is not taken while the
// socket is full.
TEST_F(Tls, WriteWhileTheSocketIsFull) {
    connect();
    net.write_at_most = 0;
    size_t done = 0;
    EXPECT_EQ(s.write("one", 3, done), tls::kErrWouldBlock);
    EXPECT_EQ(done, 3u);
    EXPECT_EQ(s.write("two", 3, done), tls::kErrWouldBlock);
    EXPECT_EQ(done, 0u);
    net.write_at_most = SIZE_MAX;
    EXPECT_EQ(s.write("two", 3, done), 0);
    EXPECT_EQ(done, 3u);
    Bytes both = record(23, "one");
    put(both, record(23, "two"));
    EXPECT_EQ(net.sent, both);
}

TEST_F(Tls, NeverAsksForMoreThanTheRecord) {
    server_answers();
    net.give(record(23, "answer"));
    ASSERT_EQ(handshake(), 0);
    char b[100];
    size_t n = 0;
    EXPECT_EQ(s.read(b, sizeof(b), n), 0);
    EXPECT_EQ(std::string(b, n), "answer");
    EXPECT_EQ(net.asked_too_much, 0u);
    EXPECT_EQ(g_host.received, (std::vector<size_t>{17, 20, 11}));
}

TEST_F(Tls, SmallReadsLeaveTheRest) {
    connect();
    net.give(record(23, "abcdef"));
    char b[4];
    size_t n = 0;
    EXPECT_EQ(s.read(b, 4, n), 0);
    EXPECT_EQ(std::string(b, n), "abcd");
    EXPECT_EQ(s.buffered(), 2u);
    EXPECT_EQ(s.read(b, 4, n), 0);
    EXPECT_EQ(std::string(b, n), "ef");
    EXPECT_EQ(s.buffered(), 0u);
    EXPECT_EQ(s.read(b, 4, n), tls::kErrWouldBlock);
    EXPECT_EQ(n, 0u);
}

TEST_F(Tls, EmptyRecordIsNotTheEnd) {
    connect();
    net.give(record(23, ""));
    net.give(record(23, "x"));
    char b[4];
    size_t n = 0;
    EXPECT_EQ(s.read(b, 4, n), 0);
    EXPECT_EQ(n, 1u);
}

TEST_F(Tls, EndsOfAConnection) {
    connect();
    net.give(record(23, "last"));
    net.give(record(21, "bye"));
    std::string got;
    EXPECT_EQ(read_all(got), tls::kErrClosedGraceful);
    EXPECT_EQ(got, "last");
    EXPECT_EQ(s.state(), tls::kClosed);
    std::string more;
    EXPECT_EQ(read_all(more), tls::kErrClosedGraceful) << "and stays so";
}

TEST_F(Tls, EndWithoutNotify) {
    connect();
    net.give(record(23, "last"));
    net.ended = true;
    std::string got;
    EXPECT_EQ(read_all(got), tls::kErrClosedNoNotify);
    EXPECT_EQ(got, "last");
}

TEST_F(Tls, EndInsideARecordIsAnError) {
    connect();
    Bytes r = record(23, "cut off");
    r.resize(8);
    net.give(r);
    net.ended = true;
    std::string got;
    EXPECT_EQ(read_all(got), tls::kErrClosedAbort) << "a cut answer must not look complete";
    EXPECT_EQ(got, "");
}

TEST_F(Tls, NotTrusted) {
    g_host.trusted = false;
    server_answers();
    EXPECT_EQ(handshake(), tls::kErrChainInvalid);
    EXPECT_EQ(s.state(), tls::kAborted);
    EXPECT_EQ(s.note(), "unknown authority");
    EXPECT_EQ(s.peer().chain.size(), 2u);
    Bytes both = record(22, "hello");
    put(both, record(21, "bad certificate"));
    EXPECT_EQ(net.sent, both) << "the server is told";
    size_t n = 1;
    EXPECT_EQ(s.write("secret", 6, n), tls::kErrChainInvalid);
    EXPECT_EQ(n, 0u);
    char b[4];
    EXPECT_EQ(s.read(b, 4, n), tls::kErrChainInvalid);
    EXPECT_EQ(s.handshake(), tls::kErrChainInvalid) << "a second try does not get further";
    EXPECT_EQ(net.sent, both) << "nothing of the program's went out";
}

// The program checks the chain itself: it is asked before anything of its own can be sent.
TEST_F(Tls, ProgramChecksTheChain) {
    g_host.trusted = false;
    s.break_on_server_auth = true;
    server_answers();
    EXPECT_EQ(handshake(), tls::kErrPeerAuthCompleted);
    EXPECT_FALSE(g_host.options.check_trust);
    EXPECT_EQ(s.state(), tls::kHandshake);
    EXPECT_EQ(s.peer().chain.size(), 2u);
    EXPECT_EQ(s.handshake(), 0);
    EXPECT_EQ(s.state(), tls::kConnected);
}

TEST_F(Tls, WriteBeforeTheProgramSawTheChain) {
    s.break_on_server_auth = true;
    server_answers();
    size_t n = 1;
    int32_t rc;
    while ((rc = s.write("secret", 6, n)) == tls::kErrWouldBlock) {}
    EXPECT_EQ(rc, tls::kErrPeerAuthCompleted);
    EXPECT_EQ(n, 0u);
}

TEST_F(Tls, CheckSwitchedOff) {
    g_host.trusted = false;
    s.verify = false;
    server_answers();
    EXPECT_EQ(handshake(), 0);
    EXPECT_FALSE(g_host.options.check_trust);
}

TEST_F(Tls, AnAnswerThatIsNotTls) {
    const std::string http = "HTTP/1.1 400 Bad Request\r\n\r\n";
    net.give(Bytes(http.begin(), http.end()));
    EXPECT_EQ(handshake(), tls::kErrProtocol);
    EXPECT_EQ(s.note(), "the server's answer is not TLS");
}

TEST_F(Tls, ALongerRecordThanTlsAllows) {
    net.give({22, 3, 3, 0xFF, 0xFF});
    EXPECT_EQ(handshake(), tls::kErrProtocol);
}

TEST_F(Tls, AlertsOfTheServer) {
    net.give(record(21, "handshake failure"));
    EXPECT_EQ(handshake(), tls::kErrPeerHandshakeFail);
    EXPECT_EQ(s.note(), "alert: handshake failure");
}

TEST_F(Tls, AlertAfterTheHandshake) {
    connect();
    net.give(record(21, "internal error"));
    std::string got;
    EXPECT_EQ(read_all(got), tls::kErrProtocol);
}

TEST_F(Tls, ConnectionEndsDuringTheHandshake) {
    net.ended = true;
    EXPECT_EQ(handshake(), tls::kErrClosedAbort);
    EXPECT_FALSE(s.note().empty());
}

TEST_F(Tls, ServerSaysByeDuringTheHandshake) {
    net.give(record(21, "bye"));
    EXPECT_EQ(handshake(), tls::kErrClosedAbort);
}

TEST_F(Tls, BrokenSocket) {
    connect();
    net.broken = tls::kErrClosedAbort;
    size_t n = 0;
    EXPECT_EQ(s.write("x", 1, n), tls::kErrClosedAbort);
    EXPECT_EQ(s.state(), tls::kAborted);
}

TEST_F(Tls, NoHost) {
    set_host_tls(nullptr);
    EXPECT_EQ(handshake(), tls::kErrClosedAbort) << "as the stub answered until 0.5.77";
    EXPECT_EQ(s.close(), 0);
}

TEST_F(Tls, HostRefusesTheOptions) {
    g_host.refuse_open = true;
    EXPECT_EQ(handshake(), tls::kErrProtocol);
    EXPECT_EQ(s.note(), "no TLS version in common");
}

TEST_F(Tls, NoCallbacks) {
    tls::Session bare(true, true);
    EXPECT_EQ(bare.handshake(), tls::kErrParam);
}

TEST_F(Tls, ServerSideAndDatagrams) {
    for (const auto& [client, stream] : {std::pair{false, true}, std::pair{true, false}}) {
        tls::Session other(client, stream);
        other.connection = &net;
        other.set_io(&sock_read, &sock_write);
        EXPECT_EQ(other.handshake(), tls::kErrProtocol);
        EXPECT_FALSE(other.note().empty());
    }
    EXPECT_EQ(g_host.opened, 0);
}

TEST_F(Tls, CloseSaysBye) {
    connect();
    EXPECT_EQ(s.close(), 0);
    EXPECT_EQ(net.sent, record(21, "bye"));
    EXPECT_EQ(s.state(), tls::kClosed);
    EXPECT_EQ(g_host.closed, 1);
    size_t n = 0;
    EXPECT_EQ(s.write("x", 1, n), tls::kErrClosedGraceful);
    char b[4];
    EXPECT_EQ(s.read(b, 4, n), tls::kErrClosedGraceful);
    EXPECT_EQ(s.close(), 0);
    EXPECT_EQ(g_host.closed, 1) << "the host's session is given back once";
    EXPECT_EQ(g_host.steps_after_close, 0);
}

TEST_F(Tls, DestroyedInTheMiddle) {
    {
        tls::Session other(true, true);
        other.connection = &net;
        other.set_io(&sock_read, &sock_write);
        EXPECT_EQ(other.handshake(), tls::kErrWouldBlock);
    }
    EXPECT_EQ(g_host.closed, 1);
}

TEST_F(Tls, AbortedByTheProgram) {
    connect();
    s.abort(-9807);
    size_t n = 0;
    EXPECT_EQ(s.write("x", 1, n), -9807);
    EXPECT_TRUE(net.sent.empty());
    EXPECT_EQ(s.state(), tls::kAborted);
}

TEST_F(Tls, Versions) {
    EXPECT_EQ(tls::wire_version(8), 0x0303);
    EXPECT_EQ(tls::ssl_protocol(0x0303), 8);
    EXPECT_EQ(tls::wire_version(0), 0);
    for (const int p : {2, 4, 7, 8, 10}) EXPECT_EQ(tls::ssl_protocol(tls::wire_version(p)), p);
}

}  // namespace
