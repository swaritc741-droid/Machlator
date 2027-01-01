// CFReadStream, CFWriteStream and CFHTTPMessage (included by core_foundation_more.inl, inside its namespaces).
//
// A stream reads or writes a file, or carries one HTTP request: the request goes to the host's network (host_net.hpp) from
// a thread of its own once the stream is opened, and the answer is read out of the stream when it is there. What a stream
// has to say to its client is said by a source of the run loops the stream is scheduled on, as on a Mac: a program that
// waits for its download turns such a loop until the client was told of the end. Sleeping Dogs (Feral's older layer) looks
// for its updates this way before anything else, and without these functions it waited for ever (2026-12-30).

// ---- a request or an answer
struct HttpMessage : objc::ObjcObject {
    bool request = false, whole_head = false, has_body = false;
    long status = 0;
    std::string method, url, version = "HTTP/1.1", reason;
    HttpHeaders headers;
    std::string head;  // what has come of a head that is not whole yet
    std::string body;

    std::string* field(const std::string& name) {
        for (auto& [k, v] : headers) {
            if (net::header_name_equal(k, name)) return &v;
        }
        return nullptr;
    }
    void add_field(const std::string& name, const std::string& value) {  // a repeated one: joined, as CFNetwork gives it
        if (std::string* const v = field(name)) *v += ", " + value;
        else headers.emplace_back(net::canonical_header_name(name), value);
    }
    bool read_head(const std::string& text) {
        std::istringstream lines(text);
        std::string line;
        bool first = true;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            if (first) {
                first = false;
                const size_t a = line.find(' '), b = a == std::string::npos ? a : line.find(' ', a + 1);
                if (a == std::string::npos) return false;
                if (request) {
                    method = line.substr(0, a);
                    url = line.substr(a + 1, b == std::string::npos ? b : b - a - 1);
                    if (b != std::string::npos) version = line.substr(b + 1);
                } else {
                    version = line.substr(0, a);
                    status = std::atol(line.c_str() + a + 1);
                    if (b != std::string::npos) reason = line.substr(b + 1);
                }
                continue;
            }
            const size_t colon = line.find(':');
            if (colon == std::string::npos) return false;
            const size_t from = line.find_first_not_of(" \t", colon + 1);
            add_field(line.substr(0, colon), from == std::string::npos ? std::string() : line.substr(from));
        }
        return !first;
    }
    // Bytes as they come from the wire. False when they are no message.
    bool append(const char* bytes, size_t n) {
        if (whole_head) {
            body.append(bytes, n);
            has_body = has_body || n != 0;
            return true;
        }
        head.append(bytes, n);
        // An answer that does not begin with a status line is one of HTTP 0.9: a body and nothing else. Feral's programs
        // collect the body of a download in an empty message so.
        constexpr std::string_view kStart = "HTTP/";
        const size_t begun = std::min(head.size(), kStart.size());
        if (!request && head.compare(0, begun, kStart.substr(0, begun)) != 0) {
            whole_head = has_body = true;
            status = 200;
            version = "HTTP/0.9";
            body.swap(head);
            return true;
        }
        size_t end = head.find("\r\n\r\n"), gap = 4;
        if (const size_t bare = head.find("\n\n"); bare < end) end = bare, gap = 2;
        if (end == std::string::npos) return true;
        whole_head = true;
        const std::string text = head.substr(0, end);
        body = head.substr(end + gap);
        has_body = !body.empty();
        head.clear();
        return read_head(text);
    }
    std::string first_line() const {
        return request ? method + " " + (url.empty() ? "/" : url) + " " + version : version + " " + std::to_string(status) + (reason.empty() ? "" : " " + reason);
    }
};
objc::ObjcClass* g_http_message = nullptr;
constexpr uint64_t kTypeIdHttpMessage = 0x117;

HttpMessage* new_http_message(bool request) {
    auto* const m = objc::make_object<HttpMessage>(g_http_message);
    m->request = request;
    return m;
}
void* data_of(const std::string& bytes) {
    return g_cf_data_create ? g_cf_data_create(nullptr, reinterpret_cast<const uint8_t*>(bytes.data()), static_cast<long>(bytes.size())) : nullptr;
}
void* fields_of(const HttpMessage* m) {
    void* const all = msg(msg(objc::lookup_class("NSMutableDictionary"), "alloc"), "init");
    for (const auto& [name, value] : m->headers) {
        void* const k = cf_make_string(name);
        void* const v = cf_make_string(value);
        msg<void>(all, "setObject:forKey:", v, k);
        for (void* const o : {k, v}) objc::release_object(static_cast<objc::ObjcObject*>(o));
    }
    return all;
}
void* new_url(const std::string& text) {
    void* const s = cf_make_string(text);
    void* const url = kept(msg(url_class(), "URLWithString:", s));
    objc::release_object(static_cast<objc::ObjcObject*>(s));
    return url;
}

void register_http_messages(auto& reg) {
    const char* const lib = "CFNetwork";
    reg(lib, "_CFHTTPMessageGetTypeID", +[]() -> uint64_t { return kTypeIdHttpMessage; });
    reg(lib, "_CFHTTPMessageCreateRequest", +[](void*, const void* method, const void* url, const void* version) -> void* {
        if (!method || !url) return nullptr;
        HttpMessage* const m = new_http_message(true);
        m->whole_head = true;
        m->method = text_of(method);
        m->url = text_of(msg(url, "absoluteString"));
        if (version) m->version = text_of(version);
        return m;
    });
    reg(lib, "_CFHTTPMessageCreateResponse", +[](void*, long status, const void* reason, const void* version) -> void* {
        HttpMessage* const m = new_http_message(false);
        m->whole_head = true;
        m->status = status;
        m->reason = text_of(reason);
        if (version) m->version = text_of(version);
        return m;
    });
    reg(lib, "_CFHTTPMessageCreateEmpty", +[](void*, uint8_t request) -> void* { return new_http_message(request != 0); });
    reg(lib, "_CFHTTPMessageCreateCopy", +[](void*, const HttpMessage* from) -> void* {
        if (!from) return nullptr;
        HttpMessage* const m = new_http_message(from->request);
        m->whole_head = from->whole_head;
        m->has_body = from->has_body;
        m->status = from->status;
        m->method = from->method;
        m->url = from->url;
        m->version = from->version;
        m->reason = from->reason;
        m->headers = from->headers;
        m->head = from->head;
        m->body = from->body;
        return m;
    });
    reg(lib, "_CFHTTPMessageAppendBytes", +[](HttpMessage* m, const char* bytes, long n) -> uint8_t {
        return m && (bytes || n == 0) && n >= 0 && m->append(bytes ? bytes : "", static_cast<size_t>(n));
    });
    reg(lib, "_CFHTTPMessageSetBody", +[](HttpMessage* m, const void* data) {
        if (!m) return;
        const auto* const p = data ? static_cast<const char*>(msg<const void*>(data, "bytes")) : nullptr;
        m->body = p ? std::string(p, static_cast<size_t>(msg<uint64_t>(data, "length"))) : std::string();
        m->has_body = data != nullptr;
    });
    reg(lib, "_CFHTTPMessageCopyBody", +[](const HttpMessage* m) -> void* { return m && m->has_body ? data_of(m->body) : nullptr; });
    reg(lib, "_CFHTTPMessageSetHeaderFieldValue", +[](HttpMessage* m, const void* name, const void* value) {
        if (!m || !name) return;
        const std::string n = text_of(name);
        std::erase_if(m->headers, [&](const auto& f) { return net::header_name_equal(f.first, n); });
        if (value) m->headers.emplace_back(net::canonical_header_name(n), text_of(value));
    });
    reg(lib, "_CFHTTPMessageCopyHeaderFieldValue", +[](HttpMessage* m, const void* name) -> void* {
        const std::string* const v = m && name ? m->field(text_of(name)) : nullptr;
        return v ? cf_make_string(*v) : nullptr;
    });
    reg(lib, "_CFHTTPMessageCopyAllHeaderFields", +[](const HttpMessage* m) -> void* { return m ? fields_of(m) : nullptr; });
    reg(lib, "_CFHTTPMessageGetResponseStatusCode", +[](const HttpMessage* m) -> long { return m ? m->status : 0; });
    reg(lib, "_CFHTTPMessageCopyResponseStatusLine", +[](const HttpMessage* m) -> void* {
        return m && !m->request && m->whole_head ? cf_make_string(m->first_line()) : nullptr;
    });
    reg(lib, "_CFHTTPMessageCopyRequestMethod", +[](const HttpMessage* m) -> void* { return m && m->request ? cf_make_string(m->method) : nullptr; });
    reg(lib, "_CFHTTPMessageCopyRequestURL", +[](const HttpMessage* m) -> void* { return m && m->request ? new_url(m->url) : nullptr; });
    reg(lib, "_CFHTTPMessageCopyVersion", +[](const HttpMessage* m) -> void* { return m ? cf_make_string(m->version) : nullptr; });
    reg(lib, "_CFHTTPMessageIsRequest", +[](const HttpMessage* m) -> uint8_t { return m && m->request; });
    reg(lib, "_CFHTTPMessageIsHeaderComplete", +[](const HttpMessage* m) -> uint8_t { return m && m->whole_head; });
    reg(lib, "_CFHTTPMessageCopySerializedMessage", +[](const HttpMessage* m) -> void* {
        if (!m) return nullptr;
        std::string out = m->first_line() + "\r\n";
        for (const auto& [name, value] : m->headers) out += name + ": " + value + "\r\n";
        return data_of(out + "\r\n" + m->body);
    });
}

// ---- streams; one to a host is made and says at its opening that there is no way there
struct HttpJob {  // one request on its way: shared by the stream and by the thread that carries it
    HostHttpRequest request;
    std::mutex mtx;
    std::condition_variable cv;
    bool done = false;           // `answer` is whole and nobody writes to it any more
    HostHttpResponse answer;
    RlSource* source = nullptr;  // the stream's, while the stream lives
};
void carry(const std::shared_ptr<HttpJob>& job) {
    std::thread([job] {
        pthread_setname_np(pthread_self(), "mlr-http");
        HostHttpResponse answer;
        host_http_request(job->request, answer);
        RlSource* source = nullptr;
        {
            std::lock_guard lock(job->mtx);
            job->answer = std::move(answer);
            job->done = true;
            if ((source = job->source)) objc::retain_object(source);
        }
        job->cv.notify_all();
        if (source) {
            compat_cf_runloop_source_signal(source);
            objc::release_object(source);
        }
    }).detach();
}

struct Stream : objc::ObjcObject {
    enum Status : long { kNotOpen = 0, kOpening = 1, kOpen = 2, kAtEnd = 5, kClosed = 6, kError = 7 };
    enum Event : uint64_t { kOpened = 1, kBytes = 2, kRoom = 4, kFailed = 8, kEnded = 16 };
    using Client = void (*)(Stream* stream, uint64_t event, void* info);
    std::string path;
    bool write = false, append = false, host = false;
    FILE* file = nullptr;
    long status = kNotOpen;
    int error = 0;  // errno of the phone
    // a request instead of a file
    HttpMessage* request = nullptr;  // retained
    bool redirects = false;
    std::shared_ptr<HttpJob> job;
    size_t at = 0;  // how much of the answer's body was read
    // who is told of it
    Client client = nullptr;
    uint64_t wanted = 0, told = 0;
    void* info = nullptr;
    void (*release_info)(void*) = nullptr;
    RlSource* source = nullptr;
    bool telling = false;

    ~Stream() {
        if (file) std::fclose(file);
        leave_job();
        if (source) {
            compat_cf_runloop_source_invalidate(source);
            objc::release_object(source);
        }
        set_client(nullptr, 0, nullptr, nullptr);
        if (request) objc::release_object(request);
    }
    void leave_job() {
        if (!job) return;
        std::lock_guard lock(job->mtx);
        job->source = nullptr;
    }
    bool failed(int code) {
        error = code;
        status = kError;
        return false;
    }
    bool open() {
        if (status != kNotOpen) return false;
        if (host) return failed(ENETUNREACH);
        if (request) {
            job = std::make_shared<HttpJob>();
            job->request.method = request->method;
            job->request.url = request->url;
            job->request.headers = request->headers;
            job->request.body.assign(request->body.begin(), request->body.end());
            job->request.follow_redirects = redirects;
            job->source = source;
            status = kOpening;
            carry(job);
            return true;
        }
        const std::string place = darwin::remap_darwin_path(path.c_str());
        if (!write && !vfs::ensure_file(place)) return failed(ENOENT);
        file = std::fopen(place.c_str(), write ? append ? "ab" : "wb" : "rb");
        if (!file) return failed(errno);
        if (write) darwin::note_host_path_changed(place);
        status = kOpen;
        wake();
        return true;
    }
    void close() {
        if (file) std::fclose(file);
        file = nullptr;
        leave_job();
        status = kClosed;
    }
    void settle() {  // the answer came meanwhile
        if (status != kOpening) return;
        std::lock_guard lock(job->mtx);
        if (job->done) status = job->answer.error ? kError : kOpen;
    }
    bool bytes_left() {
        if (status != kOpen || write) return false;
        if (job) return at < job->answer.body.size();
        const int c = std::fgetc(file);
        if (c == EOF) return false;
        std::ungetc(c, file);
        return true;
    }
    long read(uint8_t* to, long room) {
        if (status == kOpening) {
            {
                std::unique_lock lock(job->mtx);
                job->cv.wait(lock, [this] { return job->done; });
            }
            settle();
        }
        if (status == kAtEnd) return 0;
        if (status != kOpen || write || !to || room < 0) return -1;
        told &= ~uint64_t{kBytes};
        size_t n = 0;
        if (job) {
            n = std::min(static_cast<size_t>(room), job->answer.body.size() - at);
            std::memcpy(to, job->answer.body.data() + at, n);
            at += n;
        } else {
            const darwin::cold::KernelWrite kernel_write(to, static_cast<size_t>(room));
            n = std::fread(to, 1, static_cast<size_t>(room), file);
            if (n == 0 && room && std::ferror(file)) return failed(errno), -1;
        }
        if (n == 0 && room) status = kAtEnd;
        wake();
        return static_cast<long>(n);
    }
    long put(const uint8_t* from, long length) {
        if (!file || !write || !from || length < 0) return -1;
        const size_t n = std::fwrite(from, 1, static_cast<size_t>(length), file);
        if (n == 0 && length) return failed(errno), -1;
        told &= ~uint64_t{kRoom};
        wake();
        return static_cast<long>(n);
    }
    void set_client(Client c, uint64_t events, void* what, void (*release)(void*)) {
        void* const old = std::exchange(info, what);
        void (*const old_release)(void*) = std::exchange(release_info, release);
        client = events ? c : nullptr;
        wanted = events;
        if (old && old_release) x86::callable(old_release)(old);
    }
    void wake() {  // something may have to be said
        if (source && client && !telling) compat_cf_runloop_source_signal(source);
    }
    // What the client is to hear next; 0: nothing now.
    uint64_t next_event() {
        settle();
        const auto once = [this](uint64_t event) -> uint64_t {
            if (told & event) return 0;
            told |= event;
            return event;
        };
        if (status == kNotOpen || status == kOpening || status == kClosed) return 0;
        if (status == kError) return once(kFailed);
        if (const uint64_t event = once(kOpened)) return event;
        if (write) return once(kRoom);
        if (bytes_left()) return once(kBytes);
        status = kAtEnd;
        return once(kEnded);
    }
    void tell() {
        objc::retain_object(this);
        telling = true;
        bool more = true;
        for (int turn = 0; more && client && turn < 256; ++turn) {
            const uint64_t event = next_event();
            more = event != 0;
            if (event & wanted) x86::callable(client)(this, event, info);
        }
        telling = false;
        if (more) wake();
        objc::release_object(this);
    }
    RlSource* own_source() {
        if (source) return source;
        source = objc::make_object<RlSource>(g_cls_rl_source);
        source->ctx[1] = reinterpret_cast<uintptr_t>(this);
        source->ctx[9] = reinterpret_cast<uintptr_t>(+[](void* s) { static_cast<Stream*>(s)->tell(); });
        if (job) {
            std::lock_guard lock(job->mtx);
            job->source = source;
        }
        return source;
    }
};
objc::ObjcClass* g_stream = nullptr;
Stream* stream_to(const void* url, bool write) {
    void* const path = url ? msg(url, "path") : nullptr;
    if (!path) return nullptr;
    auto* const s = objc::make_object<Stream>(g_stream);
    s->path = text_of(path);
    s->write = write;
    return s;
}
Stream* stream_of_request(HttpMessage* request) {
    if (!request || !request->request) return nullptr;
    auto* const s = objc::make_object<Stream>(g_stream);
    objc::retain_object(request);
    s->request = request;
    return s;
}
struct StreamClientContext {
    long version;
    void* info;
    void* (*retain)(void*);
    void (*release)(void*);
    void* (*copy_description)(void*);
};
uint8_t set_stream_client(Stream* s, uint64_t events, Stream::Client client, const StreamClientContext* ctx) {
    if (!s) return 0;
    void* info = ctx ? ctx->info : nullptr;
    if (client && events && info && ctx->retain) info = x86::callable(ctx->retain)(info);
    s->set_client(client, client ? events : 0, client && events ? info : nullptr, client && events && ctx ? ctx->release : nullptr);
    s->wake();
    return 1;
}
void* stream_property(Stream* s, const void* key) {
    if (!s) return nullptr;
    const std::string name = text_of(key);
    const auto is = [&name](std::string_view end) { return name.ends_with(end); };
    s->settle();
    if (s->job && s->status != Stream::kOpening && !s->job->answer.error) {
        const HostHttpResponse& answer = s->job->answer;
        if (is("HTTPResponseHeader")) {
            HttpMessage* const m = new_http_message(false);
            m->whole_head = true;
            m->status = answer.status;
            if (answer.status == 200) m->reason = "OK";
            for (const auto& [k, v] : answer.headers) m->add_field(k, v);
            return m;
        }
        if (is("HTTPFinalURL")) return new_url(answer.url.empty() ? s->request->url : answer.url);
    }
    if (is("HTTPFinalRequest")) return kept(static_cast<void*>(s->request));
    if (is("FileCurrentOffset") && s->file) return kept(msg(objc::lookup_class("NSNumber"), "numberWithLongLong:", static_cast<int64_t>(std::ftell(s->file))));
    return nullptr;
}
uint8_t set_stream_property(Stream* s, const void* key, const void* value) {
    if (!s) return 0;
    const std::string name = text_of(key);
    if (name.ends_with("AppendToFile")) {
        s->append = value && msg<bool>(value, "boolValue");
        return 1;
    }
    if (!s->request) return 0;
    if (name.ends_with("ShouldAutoredirect")) s->redirects = value && msg<bool>(value, "boolValue");
    // The way to the server (a proxy, a lasting connection, what is asked of its certificate) is the phone's own.
    return 1;
}

void register_streams(auto& reg) {
    const char* const cf = "CoreFoundation";
    const char* const net_lib = "CFNetwork";
    register_http_messages(reg);
    reg(cf, "_CFReadStreamCreateWithFile", +[](void*, const void* url) -> void* { return stream_to(url, false); });
    reg(cf, "_CFWriteStreamCreateWithFile", +[](void*, const void* url) -> void* { return stream_to(url, true); });
    reg(net_lib, "_CFReadStreamCreateForHTTPRequest", +[](void*, HttpMessage* request) -> void* { return stream_of_request(request); });
    reg(net_lib, "_CFReadStreamCreateForStreamedHTTPRequest", +[](void*, HttpMessage* request, Stream* body) -> void* {
        Stream* const s = stream_of_request(request);
        if (!s || !body) return s;
        std::string& all = s->request->body;  // sent as a whole: the host asks for its length first
        uint8_t part[16384];
        if (body->status == Stream::kNotOpen) body->open();
        for (long n = 0; all.size() < (size_t{64} << 20) && (n = body->read(part, sizeof(part))) > 0;) all.append(reinterpret_cast<char*>(part), static_cast<size_t>(n));
        body->close();
        return s;
    });
    reg(cf, "_CFStreamCreatePairWithSocketToHost", +[](void*, const void*, uint32_t, void** read, void** write) {
        UE4_ONCE("CFStreamCreatePairWithSocketToHost", "connections made as streams are not here: their opening fails");
        for (void** out : {read, write}) {
            if (!out) continue;
            auto* const s = objc::make_object<Stream>(g_stream);
            s->host = true;
            s->write = out == write;
            *out = s;
        }
    });
    for (const char* name : {"_CFReadStreamOpen", "_CFWriteStreamOpen"}) {
        reg(cf, name, +[](Stream* s) -> uint8_t { return s && s->open(); });
    }
    for (const char* name : {"_CFReadStreamClose", "_CFWriteStreamClose"}) {
        reg(cf, name, +[](Stream* s) {
            if (s) s->close();
        });
    }
    for (const char* name : {"_CFReadStreamGetStatus", "_CFWriteStreamGetStatus"}) {
        reg(cf, name, +[](Stream* s) -> long {
            if (!s) return Stream::kError;
            s->settle();
            return s->status;
        });
    }
    for (const char* name : {"_CFReadStreamCopyError", "_CFWriteStreamCopyError"}) {
        reg(cf, name, +[](Stream* s) -> void* {
            if (!s) return nullptr;
            s->settle();
            if (s->status != Stream::kError) return nullptr;
            const char* domain = "NSPOSIXErrorDomain";
            int64_t code = 0;
            if (s->job) {  // kCFURLErrorTimedOut (-1001) and its like
                domain = "kCFErrorDomainCFNetwork";
                code = s->job->answer.error;
            } else {
                errno = s->error;
                darwin::sync_darwin_errno_from_host();
                code = *darwin::darwin_errno_ptr();
            }
            return kept(msg(objc::lookup_class("NSError"), "errorWithDomain:code:userInfo:", cf_make_string(domain), code, nullptr));
        });
    }
    for (const char* name : {"_CFReadStreamCopyProperty", "_CFWriteStreamCopyProperty"}) reg(cf, name, &stream_property);
    for (const char* name : {"_CFReadStreamSetProperty", "_CFWriteStreamSetProperty"}) reg(cf, name, &set_stream_property);
    for (const char* name : {"_CFReadStreamSetClient", "_CFWriteStreamSetClient"}) reg(cf, name, &set_stream_client);
    for (const char* name : {"_CFReadStreamScheduleWithRunLoop", "_CFWriteStreamScheduleWithRunLoop"}) {
        reg(cf, name, +[](Stream* s, void* loop, void* mode) {
            if (!s || !loop) return;
            compat_cf_runloop_add_source(loop, s->own_source(), mode);
            s->wake();
        });
    }
    for (const char* name : {"_CFReadStreamUnscheduleFromRunLoop", "_CFWriteStreamUnscheduleFromRunLoop"}) {
        reg(cf, name, +[](Stream* s, void* loop, void* mode) {
            if (s && s->source && loop) compat_cf_runloop_remove_source(loop, s->source, mode);
        });
    }
    reg(cf, "_CFReadStreamHasBytesAvailable", +[](Stream* s) -> uint8_t {
        if (!s) return 0;
        s->settle();
        return s->bytes_left();
    });
    reg(cf, "_CFWriteStreamCanAcceptBytes", +[](Stream* s) -> uint8_t { return s && s->write && s->status == Stream::kOpen; });
    reg(cf, "_CFReadStreamRead", +[](Stream* s, uint8_t* to, long room) -> long { return s ? s->read(to, room) : -1; });
    reg(cf, "_CFReadStreamGetBuffer", +[](Stream*, long, long* n) -> const uint8_t* {  // it has none to show: CFReadStreamRead copies
        if (n) *n = 0;
        return nullptr;
    });
    reg(cf, "_CFWriteStreamWrite", +[](Stream* s, const uint8_t* from, long length) -> long { return s ? s->put(from, length) : -1; });
    // A script that names the proxies is not run. The answer would come through this source.
    reg(net_lib, "_CFNetworkExecuteProxyAutoConfigurationURL", +[](const void*, const void*, void*, void*) -> void* {
        UE4_ONCE("CFNetworkExecuteProxyAutoConfigurationURL", "scripts that choose a proxy are not run here: NULL");
        return nullptr;
    });
}
