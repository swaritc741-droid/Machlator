// NSMethodSignature and NSInvocation (included by frameworks_foundation_more.inl, inside its namespace).
//
// LWJGL 2, the window layer of Java games, reads the window's scale this way; with no such class the call left its
// variable as it was, and the game was told a random scale (issue 275).
//
// A message with whole numbers, objects, float and double arguments, all of which travel in registers: up to eight of
// each kind. The answer may be any of these, or a structure of two or four doubles (a point, a size, a rectangle).

struct SignatureObj : objc::ObjcObject {
    std::string ret;                // "v" when nothing comes back
    std::vector<std::string> args;  // the receiver and the selector included
};
struct InvocationObj : objc::ObjcObject {
    SignatureObj* sig = nullptr;  // retained
    std::vector<std::array<uint64_t, 4>> args;
    uint64_t answer[4] = {};
    bool retained = false;
    ~InvocationObj() {
        if (retained) {
            for (size_t i = 0; sig && i < args.size(); ++i) {
                if (i != 1 && sig->args[i][0] == '@') release_any(reinterpret_cast<void*>(args[i][0]));
            }
        }
        release_any(sig);
    }
};
objc::ObjcClass* g_cls_signature = nullptr;
objc::ObjcClass* g_cls_invocation = nullptr;

// "d24@0:8q16" -> "d" and "@", ":", "q": the numbers are places in a frame that nobody reads any more.
void* new_signature(const char* types) {
    if (!types || !*types) return nullptr;
    auto* const s = objc::make_object<SignatureObj>(g_cls_signature);
    for (const char* p = types; *p;) {
        const char* const from = p;
        size_t align = 1;
        encoded_size(p, align);
        const std::string one(from, p);
        while ((*p >= '0' && *p <= '9') || *p == '-' || *p == '+') ++p;
        if (p == from) break;
        const size_t begin = std::min(one.find_first_not_of("rnNoORV"), one.size() - 1);
        if (s->ret.empty()) s->ret = one.substr(begin);
        else s->args.push_back(one.substr(begin));
    }
    return s;
}

size_t signature_size(const std::string& type) {
    size_t align = 1;
    const char* p = type.c_str();
    return encoded_size(p, align);
}
// How many doubles a structure of nothing but doubles has; 0: it is not one.
size_t only_doubles(const std::string& type) {
    if (type[0] != '{') return 0;
    size_t n = 0;
    bool name = false;
    for (const char c : type) {
        if (c == '{') name = true;
        else if (c == '=') name = false;
        else if (!name && c == 'd') ++n;
        else if (!name && c != '}') return 0;
    }
    return n;
}

// What the runtime's own methods answer that programs ask for in this way: they carry no types of their own.
const char* host_method_types(const char* sel) {
    static constexpr const char* kKnown[][2] = {
        {"backingScaleFactor", "d@:"}, {"frame", "{CGRect={CGPoint=dd}{CGSize=dd}}@:"}, {"bounds", "{CGRect={CGPoint=dd}{CGSize=dd}}@:"},
        {"toggleFullScreen:", "v@:@"}, {"setCollectionBehavior:", "v@:Q"}, {"collectionBehavior", "Q@:"},
    };
    for (const auto& k : kKnown) {
        if (sel && std::strcmp(sel, k[0]) == 0) return k[1];
    }
    return nullptr;
}

void invoke_invocation(InvocationObj* inv) {
    if (!inv || !inv->sig || inv->args.size() < 2) return;
    void* const target = reinterpret_cast<void*>(inv->args[0][0]);
    std::memset(inv->answer, 0, sizeof(inv->answer));
    if (!target || !inv->args[1][0]) return;
    uint64_t whole[8] = {};
    double real[8] = {};
    size_t w = 0, r = 0;
    bool fits = true;
    for (size_t i = 0; i < inv->args.size(); ++i) {
        const std::string& type = inv->sig->args[i];
        const size_t doubles = type[0] == 'd' || type[0] == 'f' ? 1 : only_doubles(type);
        if (doubles != 0 && doubles <= 4 && r + doubles <= 8) {
            std::memcpy(&real[r], inv->args[i].data(), doubles * 8);
            r += doubles;
        } else if (doubles == 0 && type[0] != '{' && type[0] != '(' && w < 8) {
            whole[w++] = inv->args[i][0];
        } else {
            fits = false;
        }
    }
    const std::string& ret = inv->sig->ret;
    const size_t back = ret[0] == 'd' || ret[0] == 'f' ? 1 : only_doubles(ret);
    if (!fits || ((ret[0] == '{' || ret[0] == '(') && back != 2 && back != 4)) {
        MLR_LOGW(kTag, "-[NSInvocation invoke] of %s: a structure or more arguments than there are registers, not sent",
                 reinterpret_cast<const char*>(whole[1]));
        return;
    }
    const auto send = [&](auto answer) {
        using R = decltype(answer);
        return reinterpret_cast<R (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, double, double, double,
                                      double, double, double, double, double)>(&objc::mlr_objc_msgSend)(
            whole[0], whole[1], whole[2], whole[3], whole[4], whole[5], whole[6], whole[7], real[0], real[1], real[2], real[3], real[4],
            real[5], real[6], real[7]);
    };
    if (back == 4) {
#if defined(__aarch64__)
        const NSRect v = send(NSRect{});
        std::memcpy(inv->answer, &v, sizeof(v));
#else
        const NSRect v = fw_msg<NSRect>(target, reinterpret_cast<const char*>(whole[1]));  // comes back in memory on this processor
        std::memcpy(inv->answer, &v, sizeof(v));
#endif
    } else if (back == 2) {
        const NSPoint v = send(NSPoint{});
        std::memcpy(inv->answer, &v, sizeof(v));
    } else if (back == 1) {
        const double v = send(0.0);  // a float is the lower half of the register
        std::memcpy(inv->answer, &v, sizeof(v));
    } else {
        inv->answer[0] = send(uint64_t{0});
    }
}

void register_invocation(objc::ObjcClass* nsobj, loader::SymbolResolver& resolver) {
    using objc::ObjcClass;
    using objc::ObjcObject;
    using objc::SEL;
    const auto make = [&](const char* name, size_t size) {
        ObjcClass* const c = objc::register_class(name, nsobj, size);
        resolver.register_host_symbol(std::string("_OBJC_CLASS_$_") + name, c);
        resolver.register_host_symbol(std::string("_OBJC_METACLASS_$_") + name, c->isa);
        return c;
    };
    ObjcClass* const sig = g_cls_signature = make("NSMethodSignature", sizeof(SignatureObj));
    objc::set_object_type<SignatureObj>(sig);
    CM(sig, "signatureWithObjCTypes:", +[](ObjcClass*, SEL, const char* types) -> void* {
        return objc::autorelease_object(static_cast<ObjcObject*>(new_signature(types)));
    });
    M(sig, "numberOfArguments", +[](const SignatureObj* s, SEL) -> uint64_t { return s ? s->args.size() : 0; });
    M(sig, "getArgumentTypeAtIndex:", +[](const SignatureObj* s, SEL, uint64_t i) -> const char* {
        return s && i < s->args.size() ? s->args[i].c_str() : nullptr;
    });
    M(sig, "methodReturnType", +[](const SignatureObj* s, SEL) -> const char* { return s ? s->ret.c_str() : nullptr; });
    M(sig, "methodReturnLength", +[](const SignatureObj* s, SEL) -> uint64_t { return s ? signature_size(s->ret) : 0; });
    M(sig, "isOneway", +[](const SignatureObj*, SEL) -> bool { return false; });
    ACM(nsobj, "instanceMethodSignatureForSelector:", +[](ObjcClass* cls, SEL, SEL asked) -> void* {
        const char* const types = host_method_types(asked);
        if (types && fw_msg<bool>(cls, "instancesRespondToSelector:", asked)) {
            return objc::autorelease_object(static_cast<ObjcObject*>(new_signature(types)));
        }
        MLR_LOGW(kTag, "+[%s instanceMethodSignatureForSelector:%s] -> nil: its types are not known here",
                 cls && cls->name ? cls->name : "?", asked ? asked : "(null)");
        return nullptr;
    });

    ObjcClass* const inv = g_cls_invocation = make("NSInvocation", sizeof(InvocationObj));
    objc::set_object_type<InvocationObj>(inv);
    CM(inv, "invocationWithMethodSignature:", +[](ObjcClass*, SEL, SignatureObj* s) -> void* {
        if (!s || s->args.size() < 2) return nullptr;
        auto* const v = objc::make_object<InvocationObj>(g_cls_invocation);
        v->sig = static_cast<SignatureObj*>(retain_any(s));
        v->args.resize(s->args.size());
        return objc::autorelease_object(v);
    });
    M(inv, "methodSignature", +[](InvocationObj* v, SEL) -> void* { return v ? v->sig : nullptr; });
    static void (*const put)(InvocationObj*, size_t, uint64_t) = +[](InvocationObj* v, size_t i, uint64_t value) {
        if (!v || i >= v->args.size()) return;
        if (v->retained && i != 1 && v->sig->args[i][0] == '@') {
            retain_any(reinterpret_cast<void*>(value));
            release_any(reinterpret_cast<void*>(v->args[i][0]));
        }
        v->args[i][0] = value;
    };
    M(inv, "setTarget:", +[](InvocationObj* v, SEL, void* t) { put(v, 0, reinterpret_cast<uint64_t>(t)); });
    M(inv, "target", +[](InvocationObj* v, SEL) -> void* { return v ? reinterpret_cast<void*>(v->args[0][0]) : nullptr; });
    M(inv, "setSelector:", +[](InvocationObj* v, SEL, SEL sel) { put(v, 1, reinterpret_cast<uint64_t>(sel)); });
    M(inv, "selector", +[](InvocationObj* v, SEL) -> SEL { return v ? reinterpret_cast<SEL>(v->args[1][0]) : nullptr; });
    M(inv, "setArgument:atIndex:", +[](InvocationObj* v, SEL, const void* from, int64_t i) {
        if (!v || !from || i < 0 || static_cast<size_t>(i) >= v->args.size()) return;
        const std::string& type = v->sig->args[static_cast<size_t>(i)];
        std::array<uint64_t, 4> value{};
        const size_t n = std::min(signature_size(type), sizeof(value));
        std::memcpy(&value, from, n);
        // a register holds a signed number with its sign
        const unsigned free_bits = 64 - static_cast<unsigned>(n) * 8;
        if (n < 8 && std::strchr("csil", type[0])) value[0] = static_cast<uint64_t>(static_cast<int64_t>(value[0] << free_bits) >> free_bits);
        put(v, static_cast<size_t>(i), value[0]);
        for (size_t k = 1; k < 4; ++k) v->args[static_cast<size_t>(i)][k] = value[k];
    });
    M(inv, "getArgument:atIndex:", +[](InvocationObj* v, SEL, void* to, int64_t i) {
        if (!v || !to || i < 0 || static_cast<size_t>(i) >= v->args.size()) return;
        const size_t at = static_cast<size_t>(i);
        std::memcpy(to, v->args[at].data(), std::min(signature_size(v->sig->args[at]), sizeof(v->args[at])));
    });
    M(inv, "retainArguments", +[](InvocationObj* v, SEL) {
        if (!v || v->retained) return;
        v->retained = true;
        for (size_t i = 0; i < v->args.size(); ++i) {
            if (i != 1 && v->sig->args[i][0] == '@') retain_any(reinterpret_cast<void*>(v->args[i][0]));
        }
    });
    M(inv, "argumentsRetained", +[](InvocationObj* v, SEL) -> bool { return v && v->retained; });
    M(inv, "invoke", +[](InvocationObj* v, SEL) { invoke_invocation(v); });
    M(inv, "invokeWithTarget:", +[](InvocationObj* v, SEL, void* t) {
        put(v, 0, reinterpret_cast<uint64_t>(t));
        invoke_invocation(v);
    });
    M(inv, "getReturnValue:", +[](InvocationObj* v, SEL, void* to) {
        if (v && to) std::memcpy(to, v->answer, std::min(signature_size(v->sig->ret), sizeof(v->answer)));
    });
    M(inv, "setReturnValue:", +[](InvocationObj* v, SEL, const void* from) {
        if (v && from) std::memcpy(v->answer, from, std::min(signature_size(v->sig->ret), sizeof(v->answer)));
    });
}
