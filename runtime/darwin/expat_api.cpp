// macOS brings expat as /usr/lib/libexpat.1.dylib, and programs link to it: Torchlight II (CEGUI) reads the layouts of its
// interface through it and ended in a call of nothing. The functions here have expat's names, numbers and types as its
// header documents them (expat.h, XML_Size and XML_Index of the width of a long, as in Apple's build); the reading is
// done by xml_reader.cpp. Not here: namespaces (XML_ParserCreateNS), documents of several files, the default handler.

#include "expat_api.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "../core/logger.hpp"
#include "../x86/guest.hpp"
#include "xml_reader.hpp"

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_XML";
constexpr int kStatusError = 0, kStatusOk = 1, kStatusSuspended = 2;

using StartHandler = void (*)(void* user, const char* name, const char** attributes);
using EndHandler = void (*)(void* user, const char* name);
using TextHandler = void (*)(void* user, const char* s, int n);
using InstructionHandler = void (*)(void* user, const char* target, const char* data);
using CommentHandler = void (*)(void* user, const char* s);
using PlainHandler = void (*)(void* user);
using DeclarationHandler = void (*)(void* user, const char* version, const char* encoding, int standalone);
using DoctypeHandler = void (*)(void* user, const char* name, const char* system_id, const char* public_id, int has_subset);

struct Parser final : xml::Events {
    // What the program's XML_Parser points to. The first word is what expat.h's macro XML_GetUserData reads.
    struct Head {
        void* user = nullptr;
        Parser* self = nullptr;
    } head;

    std::unique_ptr<xml::Reader> reader;
    std::string encoding;
    std::vector<char> buffer;  // XML_GetBuffer
    bool parser_as_user = false;
    StartHandler on_start = nullptr;
    EndHandler on_end = nullptr;
    TextHandler on_text = nullptr;
    InstructionHandler on_instruction = nullptr;
    CommentHandler on_comment = nullptr;
    PlainHandler on_cdata_start = nullptr, on_cdata_end = nullptr, on_doctype_end = nullptr;
    DeclarationHandler on_declaration = nullptr;
    DoctypeHandler on_doctype = nullptr;

    void begin(const char* name) {
        encoding = name ? name : "";
        reader = std::make_unique<xml::Reader>(*this, encoding.empty() ? nullptr : encoding.c_str());
    }
    void* user() { return parser_as_user ? static_cast<void*>(&head) : head.user; }

    void start_element(const char* name, const char** attributes) override {
        if (on_start) x86::callable(on_start)(user(), name, attributes);
    }
    void end_element(const char* name) override {
        if (on_end) x86::callable(on_end)(user(), name);
    }
    void text(const char* s, int n) override {
        if (on_text) x86::callable(on_text)(user(), s, n);
    }
    void comment(const char* s) override {
        if (on_comment) x86::callable(on_comment)(user(), s);
    }
    void instruction(const char* target, const char* data) override {
        if (on_instruction) x86::callable(on_instruction)(user(), target, data);
    }
    void cdata(bool begins) override {
        if (PlainHandler fn = begins ? on_cdata_start : on_cdata_end) x86::callable(fn)(user());
    }
    void declaration(const char* version, const char* name, int standalone) override {
        if (on_declaration) x86::callable(on_declaration)(user(), version, name, standalone);
    }
    void doctype(const char* name, const char* system_id, const char* public_id, bool has_subset) override {
        if (on_doctype) x86::callable(on_doctype)(user(), name, system_id, public_id, has_subset ? 1 : 0);
    }
    void doctype_end() override {
        if (on_doctype_end) x86::callable(on_doctype_end)(user());
    }
};

Parser* as_parser(void* p) { return p ? static_cast<Parser::Head*>(p)->self : nullptr; }

void* parser_create(const char* encoding) {
    auto* p = new Parser();
    p->head.self = p;
    p->begin(encoding);
    static std::atomic<bool> s_said{false};
    if (!s_said.exchange(true)) MLR_LOGI(kTag, "The program reads XML through the system's expat: the runtime's own reader answers");
    return &p->head;
}
// `memory`: the program's own malloc, realloc and free. The parser is the runtime's object and takes its memory there.
void* parser_create_mm(const char* encoding, const void* /*memory*/, const char* namespace_separator) {
    if (namespace_separator) {
        MLR_LOGW(kTag, "XML_ParserCreate_MM with namespaces: names are told as they are written");
    }
    return parser_create(encoding);
}
void parser_free(void* p) { delete as_parser(p); }
unsigned char parser_reset(void* p, const char* encoding) {
    Parser* q = as_parser(p);
    if (!q) return 0;
    auto fresh = std::make_unique<Parser>();
    fresh->head.self = q;
    *static_cast<Parser::Head*>(p) = fresh->head;
    q->parser_as_user = false;
    q->on_start = nullptr;
    q->on_end = nullptr;
    q->on_text = nullptr;
    q->on_instruction = nullptr;
    q->on_comment = nullptr;
    q->on_cdata_start = q->on_cdata_end = q->on_doctype_end = nullptr;
    q->on_declaration = nullptr;
    q->on_doctype = nullptr;
    q->begin(encoding);
    return 1;
}
int set_encoding(void* p, const char* encoding) {
    Parser* q = as_parser(p);
    if (!q || q->reader->byte_index() != 0) return kStatusError;
    q->begin(encoding);
    return kStatusOk;
}

int status_of(Parser* q, bool good, const char* s = nullptr, size_t n = 0) {
    if (!good) {
        // What the program was refused: it may have nothing to say about it but an exception.
        static std::atomic<int> s_said{0};
        if (s_said.fetch_add(1, std::memory_order_relaxed) < 8) {
            std::string first, last;
            char hex[4];
            for (size_t i = 0; i < std::min<size_t>(n, 24); ++i) {
                std::snprintf(hex, sizeof(hex), "%02x ", static_cast<unsigned char>(s[i]));
                first += hex;
            }
            for (size_t i = n > 12 ? n - 12 : 0; i < n; ++i) {
                std::snprintf(hex, sizeof(hex), "%02x ", static_cast<unsigned char>(s[i]));
                last += hex;
            }
            MLR_LOGW(kTag, "XML: %s at line %llu, column %llu, byte %lld of a piece of %zu bytes; it begins %sand ends %s",
                     xml::Reader::error_text(static_cast<int>(q->reader->error())),
                     static_cast<unsigned long long>(q->reader->line()), static_cast<unsigned long long>(q->reader->column()),
                     static_cast<long long>(q->reader->byte_index()), n, first.c_str(), last.c_str());
        }
        return kStatusError;
    }
    return q->reader->suspended() ? kStatusSuspended : kStatusOk;
}
int parse(void* p, const char* s, int n, int is_final) {
    Parser* q = as_parser(p);
    if (!q || n < 0 || (!s && n > 0)) {
        MLR_LOGW(kTag, "XML_Parse(%p, %p, %d bytes): refused", p, static_cast<const void*>(s), n);
        return kStatusError;
    }
    return status_of(q, q->reader->feed(s ? s : "", static_cast<size_t>(n), is_final != 0), s, static_cast<size_t>(n));
}
void* get_buffer(void* p, int n) {
    Parser* q = as_parser(p);
    if (!q || n < 0) return nullptr;
    if (q->buffer.size() < static_cast<size_t>(n) + 1) q->buffer.resize(static_cast<size_t>(n) + 1);
    return q->buffer.data();
}
int parse_buffer(void* p, int n, int is_final) {
    Parser* q = as_parser(p);
    if (!q || n < 0 || static_cast<size_t>(n) > q->buffer.size()) return kStatusError;
    return status_of(q, q->reader->feed(q->buffer.data(), static_cast<size_t>(n), is_final != 0), q->buffer.data(),
                     static_cast<size_t>(n));
}
int stop_parser(void* p, unsigned char resumable) {
    Parser* q = as_parser(p);
    return q && q->reader->stop(resumable != 0) ? kStatusOk : kStatusError;
}
int resume_parser(void* p) {
    Parser* q = as_parser(p);
    return q ? status_of(q, q->reader->resume()) : kStatusError;
}

void set_user_data(void* p, void* user) {
    if (p) static_cast<Parser::Head*>(p)->user = user;
}
void use_parser_as_handler_arg(void* p) {
    if (Parser* q = as_parser(p)) q->parser_as_user = true;
}
void set_element_handler(void* p, StartHandler start, EndHandler end) {
    if (Parser* q = as_parser(p)) {
        q->on_start = start;
        q->on_end = end;
    }
}
void set_start_handler(void* p, StartHandler fn) {
    if (Parser* q = as_parser(p)) q->on_start = fn;
}
void set_end_handler(void* p, EndHandler fn) {
    if (Parser* q = as_parser(p)) q->on_end = fn;
}
void set_text_handler(void* p, TextHandler fn) {
    if (Parser* q = as_parser(p)) q->on_text = fn;
}
void set_instruction_handler(void* p, InstructionHandler fn) {
    if (Parser* q = as_parser(p)) q->on_instruction = fn;
}
void set_comment_handler(void* p, CommentHandler fn) {
    if (Parser* q = as_parser(p)) q->on_comment = fn;
}
void set_cdata_handler(void* p, PlainHandler start, PlainHandler end) {
    if (Parser* q = as_parser(p)) {
        q->on_cdata_start = start;
        q->on_cdata_end = end;
    }
}
void set_cdata_start_handler(void* p, PlainHandler fn) {
    if (Parser* q = as_parser(p)) q->on_cdata_start = fn;
}
void set_cdata_end_handler(void* p, PlainHandler fn) {
    if (Parser* q = as_parser(p)) q->on_cdata_end = fn;
}
void set_declaration_handler(void* p, DeclarationHandler fn) {
    if (Parser* q = as_parser(p)) q->on_declaration = fn;
}
void set_doctype_handler(void* p, DoctypeHandler start, PlainHandler end) {
    if (Parser* q = as_parser(p)) {
        q->on_doctype = start;
        q->on_doctype_end = end;
    }
}
void set_doctype_start_handler(void* p, DoctypeHandler fn) {
    if (Parser* q = as_parser(p)) q->on_doctype = fn;
}
void set_doctype_end_handler(void* p, PlainHandler fn) {
    if (Parser* q = as_parser(p)) q->on_doctype_end = fn;
}
// What no other handler takes, as it stands in the document. Nothing is told through it here.
void set_default_handler(void* /*p*/, TextHandler fn) {
    static std::atomic<bool> s_said{false};
    if (fn && !s_said.exchange(true)) MLR_LOGW(kTag, "XML_SetDefaultHandler: what no other handler takes is not told");
}

int error_code(void* p) {
    Parser* q = as_parser(p);
    return q ? static_cast<int>(q->reader->error()) : 0;
}
const char* error_string(int code) { return xml::Reader::error_text(code); }
unsigned long current_line(void* p) {
    Parser* q = as_parser(p);
    return q ? static_cast<unsigned long>(q->reader->line()) : 0;
}
unsigned long current_column(void* p) {
    Parser* q = as_parser(p);
    return q ? static_cast<unsigned long>(q->reader->column()) : 0;
}
long current_byte(void* p) {
    Parser* q = as_parser(p);
    return q ? static_cast<long>(q->reader->byte_index()) : -1;
}
int specified_attributes(void* p) {
    Parser* q = as_parser(p);
    return q ? q->reader->attribute_count() : -1;
}
const char* version() { return "expat_2.5.0"; }
struct Version {
    int major, minor, micro;
};
Version version_info() { return {2, 5, 0}; }

}  // namespace

void register_expat(loader::SymbolResolver& resolver) {
    const auto reg = [&resolver](const char* name, auto fn) {
        resolver.register_host_library_symbol("libexpat.1.dylib", name, reinterpret_cast<void*>(x86::host_fn(fn)));
    };
    reg("_XML_ParserCreate", &parser_create);
    reg("_XML_ParserCreate_MM", &parser_create_mm);
    reg("_XML_ParserFree", &parser_free);
    reg("_XML_ParserReset", &parser_reset);
    reg("_XML_SetEncoding", &set_encoding);
    reg("_XML_Parse", &parse);
    reg("_XML_GetBuffer", &get_buffer);
    reg("_XML_ParseBuffer", &parse_buffer);
    reg("_XML_StopParser", &stop_parser);
    reg("_XML_ResumeParser", &resume_parser);
    reg("_XML_SetUserData", &set_user_data);
    reg("_XML_UseParserAsHandlerArg", &use_parser_as_handler_arg);
    reg("_XML_SetElementHandler", &set_element_handler);
    reg("_XML_SetStartElementHandler", &set_start_handler);
    reg("_XML_SetEndElementHandler", &set_end_handler);
    reg("_XML_SetCharacterDataHandler", &set_text_handler);
    reg("_XML_SetProcessingInstructionHandler", &set_instruction_handler);
    reg("_XML_SetCommentHandler", &set_comment_handler);
    reg("_XML_SetCdataSectionHandler", &set_cdata_handler);
    reg("_XML_SetStartCdataSectionHandler", &set_cdata_start_handler);
    reg("_XML_SetEndCdataSectionHandler", &set_cdata_end_handler);
    reg("_XML_SetXmlDeclHandler", &set_declaration_handler);
    reg("_XML_SetDoctypeDeclHandler", &set_doctype_handler);
    reg("_XML_SetStartDoctypeDeclHandler", &set_doctype_start_handler);
    reg("_XML_SetEndDoctypeDeclHandler", &set_doctype_end_handler);
    reg("_XML_SetDefaultHandler", &set_default_handler);
    reg("_XML_SetDefaultHandlerExpand", &set_default_handler);
    reg("_XML_GetErrorCode", &error_code);
    reg("_XML_ErrorString", &error_string);
    reg("_XML_GetCurrentLineNumber", &current_line);
    reg("_XML_GetCurrentColumnNumber", &current_column);
    reg("_XML_GetCurrentByteIndex", &current_byte);
    reg("_XML_GetSpecifiedAttributeCount", &specified_attributes);
    reg("_XML_ExpatVersion", &version);
    reg("_XML_ExpatVersionInfo", &version_info);
}

}  // namespace machlator::darwin
