// Part of jni_bridge.cpp (inside its anonymous namespace, after VmThread, to_bytes, to_byte_arrays, take_jni_exception and
// run_on_jni_stack): the TLS sessions of the runtime's Secure Transport (HostTlsFns, host_net.hpp) -> HostTls.kt.
// tests/test_tls includes it too and runs it on the PC's JVM.

jclass g_tls_cls = nullptr;
jmethodID g_tls_open = nullptr, g_tls_step = nullptr, g_tls_peer = nullptr, g_tls_close = nullptr;

// Reads the answers of HostTls.step and HostTls.peer (big-endian). Past the end: zeros, and ok() is false.
class TlsAnswer {
public:
    TlsAnswer(JNIEnv* env, jbyteArray a) {
        if (!a) return;
        bytes_.resize(static_cast<size_t>(env->GetArrayLength(a)));
        if (!bytes_.empty()) {
            env->GetByteArrayRegion(a, 0, static_cast<jsize>(bytes_.size()), reinterpret_cast<jbyte*>(bytes_.data()));
        }
    }
    uint32_t number(int size) {
        uint32_t v = 0;
        for (int i = 0; i < size; ++i) v = v << 8 | (at_ < bytes_.size() ? bytes_[at_] : (ok_ = false, uint8_t{0})), ++at_;
        return v;
    }
    std::vector<uint8_t> block(size_t n) {
        if (at_ > bytes_.size() || n > bytes_.size() - at_) {
            ok_ = false;
            return {};
        }
        std::vector<uint8_t> out(bytes_.begin() + static_cast<ptrdiff_t>(at_), bytes_.begin() + static_cast<ptrdiff_t>(at_ + n));
        at_ += n;
        return out;
    }
    std::string text(size_t n) {
        const auto b = block(n);
        return {b.begin(), b.end()};
    }
    size_t left() const { return at_ < bytes_.size() ? bytes_.size() - at_ : 0; }
    bool ok() const { return ok_; }

private:
    std::vector<uint8_t> bytes_;
    size_t at_ = 0;
    bool ok_ = true;
};

// Runs `fn(env)` on a thread the VM knows, with room for its references. false: it did not run, or a Java exception came
// out of it (`why` says which).
template <typename Fn>
bool with_tls_env(std::string& why, Fn&& fn) {
    bool ok = false;
    run_on_jni_stack([&] {
        VmThread vm;
        JNIEnv* env = vm.env();
        if (!env || !g_tls_cls) {
            why = "the TLS bridge is not available";
            return;
        }
        if (env->PushLocalFrame(64) != 0) {
            env->ExceptionClear();
            why = "out of JNI references";
            return;
        }
        fn(env);
        ok = !env->ExceptionCheck();
        if (!ok) why = take_jni_exception(env);
        env->PopLocalFrame(nullptr);
    });
    return ok;
}

uint64_t host_tls_open(const machlator::frameworks::HostTlsOptions& o, std::string& why) {
    jlong id = 0;
    const bool ok = with_tls_env(why, [&](JNIEnv* env) {
        std::vector<std::vector<uint8_t>> alpn;
        for (const auto& p : o.alpn) alpn.emplace_back(p.begin(), p.end());
        id = env->CallStaticLongMethod(g_tls_cls, g_tls_open, to_bytes(env, o.host), to_byte_arrays(env, alpn),
                                       static_cast<jint>(o.min_version), static_cast<jint>(o.max_version),
                                       static_cast<jboolean>(o.check_trust), to_byte_arrays(env, o.anchors),
                                       static_cast<jboolean>(o.anchors_only));
    });
    return ok ? static_cast<uint64_t>(id) : 0;
}

void host_tls_step(uint64_t id, machlator::frameworks::HostTlsOp op, const uint8_t* data, size_t n,
                   machlator::frameworks::HostTlsStep& r) {
    using machlator::frameworks::HostTlsStatus;
    if (n > (64u << 20)) {
        r.message = "more than 64 MiB in one write";
        return;
    }
    const bool ran = with_tls_env(r.message, [&](JNIEnv* env) {
        TlsAnswer a(env, static_cast<jbyteArray>(env->CallStaticObjectMethod(
                             g_tls_cls, g_tls_step, static_cast<jlong>(id), static_cast<jint>(op), to_bytes(env, data, n))));
        const uint32_t status = a.number(1);
        r.connected = a.number(1) != 0;
        r.to_net = a.block(a.number(4));
        r.plain = a.block(a.number(4));
        r.message = a.text(a.left());
        r.status = a.ok() && status <= 3 ? static_cast<HostTlsStatus>(status) : HostTlsStatus::kFailed;
    });
    if (!ran) {
        r.status = HostTlsStatus::kFailed;
        r.connected = false;
    }
}

void host_tls_peer(uint64_t id, machlator::frameworks::HostTlsPeer& p) {
    std::string why;
    (void)with_tls_env(why, [&](JNIEnv* env) {
        TlsAnswer a(env, static_cast<jbyteArray>(env->CallStaticObjectMethod(g_tls_cls, g_tls_peer, static_cast<jlong>(id))));
        p.version = static_cast<uint16_t>(a.number(2));
        p.cipher = static_cast<uint16_t>(a.number(2));
        p.alpn = a.text(a.number(1));
        p.chain.clear();
        for (uint32_t i = a.number(2); i && a.ok(); --i) p.chain.push_back(a.block(a.number(4)));
        if (!a.ok()) p = {};
    });
}

void host_tls_close(uint64_t id) {
    std::string why;
    (void)with_tls_env(why, [&](JNIEnv* env) { env->CallStaticVoidMethod(g_tls_cls, g_tls_close, static_cast<jlong>(id)); });
}

// On a thread of the app's class loader, as every lookup of the app's classes. nullptr: HostTls is not there.
const machlator::frameworks::HostTlsFns* find_host_tls(JNIEnv* env) {
    static const machlator::frameworks::HostTlsFns s_fns{&host_tls_open, &host_tls_step, &host_tls_peer, &host_tls_close};
    if (g_tls_cls) return &s_fns;
    jclass c = env->FindClass("com/K1rAQu/Machlator/HostTls");
    if (c) {
        g_tls_open = env->GetStaticMethodID(c, "open", "([B[[BIIZ[[BZ)J");
        g_tls_step = env->GetStaticMethodID(c, "step", "(JI[B)[B");
        g_tls_peer = env->GetStaticMethodID(c, "peer", "(J)[B");
        g_tls_close = env->GetStaticMethodID(c, "close", "(J)V");
    }
    if (env->ExceptionCheck() || !c || !g_tls_open || !g_tls_step || !g_tls_peer || !g_tls_close) {
        env->ExceptionClear();
        return nullptr;
    }
    g_tls_cls = static_cast<jclass>(env->NewGlobalRef(c));
    return &s_fns;
}
