// A reader of XML that tells what it meets as it goes, chunk by chunk: what expat does for a program. macOS has expat
// as a system library; Android has none that an app may open. Torchlight II reads the layouts of its interface with it.
// Written from the XML 1.0 recommendation and expat's documented interface; expat_api.cpp gives it expat's names.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "charset.hpp"

namespace machlator::xml {

// expat's error numbers.
enum class Error : int {
    kNone = 0,
    kNoMemory = 1,
    kSyntax = 2,
    kNoElements = 3,
    kInvalidToken = 4,
    kUnclosedToken = 5,
    kPartialChar = 6,
    kTagMismatch = 7,
    kDuplicateAttribute = 8,
    kJunkAfterDocElement = 9,
    kUndefinedEntity = 11,
    kRecursiveEntityRef = 12,
    kAsyncEntity = 13,
    kBadCharRef = 14,
    kMisplacedXmlPi = 17,
    kUnknownEncoding = 18,
    kUnclosedCdataSection = 20,
    kSuspended = 33,
    kNotSuspended = 34,
    kAborted = 35,
    kFinished = 36,
};

// What the reader tells. Every text is UTF-8; names and attributes end in a zero, the pieces of text do not.
struct Events {
    virtual ~Events() = default;
    virtual void start_element(const char* name, const char** attributes) = 0;  // name, value, name, value, ..., null
    virtual void end_element(const char* name) = 0;
    virtual void text(const char* s, int n) = 0;
    virtual void comment(const char* s) = 0;
    virtual void instruction(const char* target, const char* data) = 0;
    virtual void cdata(bool begins) = 0;
    virtual void declaration(const char* version, const char* encoding, int standalone) = 0;  // standalone -1: not said
    virtual void doctype(const char* name, const char* system_id, const char* public_id, bool has_subset) = 0;
    virtual void doctype_end() = 0;
};

class Reader {
public:
    // `encoding`: the code set to read in whatever the document says; null or empty: the document's own.
    Reader(Events& to, const char* encoding);

    // The next bytes of the document; `last`: no more follow. False: error().
    bool feed(const char* bytes, size_t n, bool last);
    // Out of a handler. Not resumable: nothing more is read, the error is kAborted. Resumable: feed() returns, and
    // resume() goes on with the same bytes.
    bool stop(bool resumable);
    bool resume();
    bool suspended() const { return suspended_; }
    bool finished() const { return finished_; }

    Error error() const { return error_; }
    // Where the thing being told begins, or the error.
    uint64_t line() const;    // from 1
    uint64_t column() const;  // from 0
    int64_t byte_index() const { return static_cast<int64_t>(dropped_ + at_); }
    int attribute_count() const { return attribute_words_; }

    static const char* error_text(int code);

private:
    enum class Got { kDone, kMore, kError };
    struct Source {
        std::string_view text;
        size_t pos = 0;
        bool whole = false;  // nothing can follow `text`
        bool document = false;
    };

    Got fail(Error e);
    bool decode(const char* bytes, size_t n, bool last);
    bool choose_encoding(bool last);
    bool run(bool last);
    Got step(Source& s);
    Got start_tag(Source& s);
    Got end_tag(Source& s);
    Got instruction(Source& s);
    Got doctype(Source& s);
    void entities_of(std::string_view subset);
    Got character_data(Source& s);
    Got reference(Source& s);
    bool tell_text(std::string_view t);
    bool add_value(std::string& out, std::string_view raw, int depth);
    bool halted() const { return stopped_ || suspended_; }
    void move_to(size_t pos);

    Events& to_;
    std::string forced_;                       // the encoding the program named
    std::string raw_;                          // bytes not decoded yet
    std::unique_ptr<charset::Converter> converter_;
    bool encoding_known_ = false;
    std::string buf_;                          // decoded, UTF-8
    size_t pos_ = 0;                           // read up to here
    size_t at_ = 0;                            // begin of what is being told, in buf_
    uint64_t dropped_ = 0;                     // decoded bytes already taken out of buf_
    uint64_t line_ = 1, column_ = 0;           // of at_
    std::vector<std::string> open_;            // names of the open elements
    std::unordered_map<std::string, std::string> entities_;
    std::vector<std::string> expanding_;       // entities whose text is being read
    size_t expanded_ = 0;                      // characters that came out of entities
    std::vector<std::string> attribute_text_;
    std::vector<const char*> attribute_list_;
    int attribute_words_ = 0;
    bool any_ = false;                         // something of the document was read
    bool had_root_ = false, had_doctype_ = false, in_cdata_ = false;
    bool stopped_ = false, suspended_ = false, finished_ = false, last_ = false;
    Error error_ = Error::kNone;
};

}  // namespace machlator::xml
