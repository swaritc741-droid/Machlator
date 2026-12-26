// The library TlsJniTest.kt loads: a program that uses Secure Transport as libcurl does, over a real socket, with the TLS
// of the JVM it runs in, through the same bridge as on the phone (host_tls_jni.inl).

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <jni.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "frameworks/secure_transport.hpp"

using namespace machlator::frameworks;

namespace {

JavaVM* g_vm = nullptr;

// What host_tls_jni.inl expects of jni_bridge.cpp.
class VmThread {
public:
    VmThread() { g_vm->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6); }
    JNIEnv* env() const { return env_; }

private:
    JNIEnv* env_ = nullptr;
};
jbyteArray to_bytes(JNIEnv* env, const void* p, size_t n) {
    jbyteArray a = env->NewByteArray(static_cast<jsize>(n));
    if (a && n) env->SetByteArrayRegion(a, 0, static_cast<jsize>(n), static_cast<const jbyte*>(p));
    return a;
}
jbyteArray to_bytes(JNIEnv* env, const std::string& s) { return to_bytes(env, s.data(), s.size()); }
jobjectArray to_byte_arrays(JNIEnv* env, const std::vector<std::vector<uint8_t>>& list) {
    jobjectArray a = env->NewObjectArray(static_cast<jsize>(list.size()), env->FindClass("[B"), nullptr);
    for (size_t i = 0; a && i < list.size(); ++i) {
        env->SetObjectArrayElement(a, static_cast<jsize>(i), to_bytes(env, list[i].data(), list[i].size()));
    }
    return a;
}
template <typename Fn>
void run_on_jni_stack(Fn&& fn) { fn(); }
std::string text_of(JNIEnv* env, jstring s) {
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out = c;
    env->ReleaseStringUTFChars(s, c);
    return out;
}
std::string take_jni_exception(JNIEnv* env) {
    jthrowable exc = env->ExceptionOccurred();
    env->ExceptionClear();
    jmethodID m = env->GetMethodID(env->GetObjectClass(exc), "toString", "()Ljava/lang/String;");
    return text_of(env, static_cast<jstring>(env->CallObjectMethod(exc, m)));
}

#include "host_tls_jni.inl"

// ---- the socket, as curl's SocketRead / SocketWrite use it

struct Net {
    int fd = -1;
    bool blocking = false;
};
bool would_block() {
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}
void close_socket(int fd) {
#ifdef _WIN32
    closesocket(fd);
#else
    ::close(fd);
#endif
}
int32_t net_read(const void* c, void* data, size_t* n) {
    const auto& net = *static_cast<const Net*>(c);
    const size_t want = *n;
    size_t got = 0;
    int32_t rc = 0;
    while (got < want) {  // a blocking socket waits here for all that was asked for
        const auto k = recv(net.fd, static_cast<char*>(data) + got, static_cast<int>(want - got), 0);
        if (k > 0) {
            got += static_cast<size_t>(k);
            continue;
        }
        rc = k == 0 ? tls::kErrClosedGraceful : would_block() ? tls::kErrWouldBlock : tls::kErrClosedAbort;
        break;
    }
    *n = got;
    return rc;
}
int32_t net_write(const void* c, const void* data, size_t* n) {
    const auto& net = *static_cast<const Net*>(c);
    const size_t want = *n;
    size_t put = 0;
    int32_t rc = 0;
    while (put < want) {
        const auto k = send(net.fd, static_cast<const char*>(data) + put, static_cast<int>(want - put), 0);
        if (k > 0) {
            put += static_cast<size_t>(k);
            continue;
        }
        rc = would_block() ? tls::kErrWouldBlock : tls::kErrClosedAbort;
        break;
    }
    *n = put;
    return rc;
}
void wait_for(int fd, bool to_write) {
    fd_set r, w;
    FD_ZERO(&r);
    FD_ZERO(&w);
    FD_SET(fd, &r);
    if (to_write) FD_SET(fd, &w);
    timeval tv{0, 200000};
    select(fd + 1, &r, to_write ? &w : nullptr, nullptr, &tv);
}

int connect_to(const std::string& address, int port) {
#ifdef _WIN32
    WSADATA d;
    WSAStartup(MAKEWORD(2, 2), &d);
#endif
    addrinfo hints{}, *list = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(address.c_str(), std::to_string(port).c_str(), &hints, &list) != 0) return -1;
    int fd = static_cast<int>(socket(list->ai_family, SOCK_STREAM, 0));
    if (connect(fd, list->ai_addr, static_cast<int>(list->ai_addrlen)) != 0) {
        close_socket(fd);
        fd = -1;
    }
    freeaddrinfo(list);
    return fd;
}

enum Flags { kBreakOnAuth = 1, kNoVerify = 2, kBlocking = 4, kAnchorsOnly = 8, kHttp = 16 };

}  // namespace

extern "C" JNIEXPORT jstring JNICALL Java_com_K1rAQu_Machlator_TlsJniTest_fetch(
    JNIEnv* env, jclass, jstring address, jint port, jstring host, jint flags, jstring alpn, jbyteArray anchor, jint upload) {
    env->GetJavaVM(&g_vm);
    const auto* fns = find_host_tls(env);
    if (!fns) return env->NewStringUTF("no bridge");
    set_host_tls(fns);

    Net net{connect_to(text_of(env, address), port), (flags & kBlocking) != 0};
    if (net.fd < 0) return env->NewStringUTF("no connection");
    if (!net.blocking) {
#ifdef _WIN32
        u_long on = 1;
        ioctlsocket(net.fd, FIONBIO, &on);
#else
        fcntl(net.fd, F_SETFL, O_NONBLOCK);
#endif
    }
    const auto begin = std::chrono::steady_clock::now();
    auto late = [&] { return std::chrono::steady_clock::now() - begin > std::chrono::seconds(25); };

    std::string report;
    {
        tls::Session s(true, true);
        s.connection = &net;
        s.set_io(&net_read, &net_write);
        s.options.host = text_of(env, host);
        if (const std::string a = text_of(env, alpn); !a.empty()) s.options.alpn = {a};
        if (anchor) {
            TlsAnswer raw(env, anchor);
            s.options.anchors.push_back(raw.block(raw.left()));
        }
        s.options.anchors_only = (flags & kAnchorsOnly) != 0;
        s.break_on_server_auth = (flags & kBreakOnAuth) != 0;
        s.verify = !(flags & kNoVerify);

        int32_t rc;
        int asked = 0;
        for (;;) {
            rc = s.handshake();
            if (rc == tls::kErrPeerAuthCompleted && !asked++) continue;  // the program looked at the chain and goes on
            if (rc != tls::kErrWouldBlock || late()) break;
            wait_for(net.fd, false);
        }
        report = "rc=" + std::to_string(rc) + " asked=" + std::to_string(asked) + " version=" +
                 std::to_string(s.peer().version) + " cipher=" + std::to_string(s.peer().cipher) + " alpn=" + s.peer().alpn +
                 " chain=" + std::to_string(s.peer().chain.size());

        std::string out, in;
        if (rc == 0) {
            if (flags & kHttp) {
                out = "GET / HTTP/1.1\r\nHost: " + s.options.host + "\r\nConnection: close\r\nAccept: */*\r\n\r\n";
            } else {  // the test's own server: a length, so many bytes; the bytes come back
                for (int i = 3; i >= 0; --i) out += static_cast<char>(upload >> (i * 8));
                uint32_t x = 1;
                for (int i = 0; i < upload; ++i) out += static_cast<char>((x = x * 1664525u + 1013904223u) >> 24);
            }
            size_t at = 0;
            int32_t w = 0;
            while (at < out.size() && !late()) {
                size_t done = 0;
                w = s.write(out.data() + at, std::min<size_t>(out.size() - at, 100000), done);
                at += done;
                while (w == tls::kErrWouldBlock && !late()) {  // as curl: until what was taken has gone
                    wait_for(net.fd, true);
                    w = s.write(nullptr, 0, done);
                }
                if (w) break;
            }
            report += " wrote=" + std::to_string(w);
            std::vector<char> b(16384);
            int32_t end;
            for (;;) {
                size_t done = 0;
                end = s.read(b.data(), b.size(), done);
                in.append(b.data(), done);
                if ((end && end != tls::kErrWouldBlock) || late()) break;
                if (end) wait_for(net.fd, false);
            }
            report += " end=" + std::to_string(end) + " got=" + std::to_string(in.size());
            if (flags & kHttp) {
                report += " first=" + in.substr(0, in.find('\r'));
            } else {
                report += in == out.substr(4) ? " same" : " DIFFERENT";
            }
        }
        report += " state=" + std::to_string(s.state()) + " note=" + s.note();
        s.close();
    }
    close_socket(net.fd);
    return env->NewStringUTF(report.c_str());
}
