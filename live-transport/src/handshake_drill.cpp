#include <live_transport/handshake_drill.hpp>

#include <algorithm>
#include <set>
#include <thread>

namespace live_transport {

using trading_platform::adapters::DhanFeedFrame;
using trading_platform::adapters::DhanFeedFrameKind;
using trading_platform::adapters::DhanFeedInstrument;
using trading_platform::adapters::DhanFeedMode;
using trading_platform::adapters::DhanFeedOpenStatus;
using trading_platform::adapters::DhanFeedSubscription;
using trading_platform::adapters::DhanFeedTransportPort;
using trading_platform::adapters::HttpHeader;
using trading_platform::adapters::HttpMethod;
using trading_platform::adapters::HttpRequest;
using trading_platform::adapters::HttpResponse;
using trading_platform::adapters::HttpResult;
using trading_platform::adapters::HttpTransportPort;
using trading_platform::adapters::TransportFailure;
using std::chrono::milliseconds;

namespace {

constexpr std::uint16_t http_ok = 200;
constexpr milliseconds feed_poll_interval{10};
// Upper bound on frames drained after close(); the queue is bounded far below.
constexpr std::size_t max_drain_frames = 1U << 20;

// Parses 1 to 10 decimal digits, nothing else (no sign, no space).
std::optional<std::uint64_t> parse_unsigned(std::string_view text) noexcept
{
    if (text.empty() || text.size() > 10) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return value;
}

// Splits on `separator`; empty pieces are kept (and refused by the callers).
std::vector<std::string_view> split(std::string_view text, char separator)
{
    std::vector<std::string_view> parts;
    std::size_t start = 0;
    for (;;) {
        const std::size_t at = text.find(separator, start);
        if (at == std::string_view::npos) {
            parts.push_back(text.substr(start));
            return parts;
        }
        parts.push_back(text.substr(start, at - start));
        start = at + 1;
    }
}

// ---------------------------------------------------------------------------
// Strict JSON reader that keeps only what one path asks for
// ---------------------------------------------------------------------------

class JsonPathReader {
  public:
    enum class Mode : std::uint8_t {
        COUNT = 0,    // Count the elements of the array at the path.
        CAPTURE = 1,  // Decode the string at the path into `capture`.
    };

    JsonPathReader(std::string_view text, std::span<const std::string> path, Mode mode,
                   std::string* capture) noexcept
        : s_{text}, path_{path}, mode_{mode}, capture_{capture}
    {}

    // nullopt if the document is strict JSON and the path holds the expected
    // type. Throws std::bad_alloc only.
    std::optional<JsonPathError> run()
    {
        if (s_.size() > max_response_body_bytes) {
            return JsonPathError::TOO_LARGE;
        }
        if (value(0, 0)) {
            skip_ws();
            if (pos_ != s_.size()) {
                fail(JsonPathError::MALFORMED);
            }
        }
        if (error_) {
            return error_;
        }
        if (!found_) {
            return JsonPathError::NOT_FOUND;
        }
        if (wrong_type_) {
            return JsonPathError::WRONG_TYPE;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::size_t count() const noexcept { return count_; }

  private:
    static constexpr std::size_t diverged = static_cast<std::size_t>(-1);

    bool fail(JsonPathError e) noexcept
    {
        if (!error_) {
            error_ = e;
        }
        return false;
    }

    [[nodiscard]] bool at_end() const noexcept { return pos_ >= s_.size(); }
    [[nodiscard]] char peek() const noexcept { return s_[pos_]; }

    void skip_ws() noexcept
    {
        while (!at_end() && (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r')) {
            ++pos_;
        }
    }

    // `depth` counts the containers around this value; `matched` is the
    // number of path members matched on the way here, or `diverged`.
    bool value(std::size_t depth, std::size_t matched)
    {
        skip_ws();
        if (at_end()) {
            return fail(JsonPathError::MALFORMED);
        }
        const bool target = matched == path_.size();
        if (target) {
            found_ = true;
        }
        const char c = peek();
        if (c == '{') {
            wrong_type_ = wrong_type_ || target;
            return object(depth + 1, matched);
        }
        if (c == '[') {
            const bool counting = target && mode_ == Mode::COUNT;
            wrong_type_ = wrong_type_ || (target && !counting);
            return array(depth + 1, counting);
        }
        if (c == '"') {
            const bool capturing = target && mode_ == Mode::CAPTURE;
            wrong_type_ = wrong_type_ || (target && !capturing);
            return string(capturing ? capture_ : nullptr);
        }
        wrong_type_ = wrong_type_ || target;
        if (c == 't') {
            return literal("true");
        }
        if (c == 'f') {
            return literal("false");
        }
        if (c == 'n') {
            return literal("null");
        }
        return number();
    }

    bool object(std::size_t depth, std::size_t matched)
    {
        if (depth > drill_json_max_depth) {
            return fail(JsonPathError::TOO_DEEP);
        }
        ++pos_;  // '{'
        skip_ws();
        if (!at_end() && peek() == '}') {
            ++pos_;
            return true;
        }
        std::set<std::string, std::less<>> names;
        for (;;) {
            skip_ws();
            if (at_end() || peek() != '"') {
                return fail(JsonPathError::MALFORMED);
            }
            std::string name;
            if (!string(&name)) {
                return false;
            }
            if (!names.insert(name).second) {
                return fail(JsonPathError::MALFORMED);  // Duplicate member name.
            }
            skip_ws();
            if (at_end() || peek() != ':') {
                return fail(JsonPathError::MALFORMED);
            }
            ++pos_;
            const bool next =
                matched != diverged && matched < path_.size() && name == path_[matched];
            if (!value(depth, next ? matched + 1 : diverged)) {
                return false;
            }
            skip_ws();
            if (at_end()) {
                return fail(JsonPathError::MALFORMED);
            }
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == '}') {
                ++pos_;
                return true;
            }
            return fail(JsonPathError::MALFORMED);
        }
    }

    bool array(std::size_t depth, bool counting)
    {
        if (depth > drill_json_max_depth) {
            return fail(JsonPathError::TOO_DEEP);
        }
        ++pos_;  // '['
        skip_ws();
        if (!at_end() && peek() == ']') {
            ++pos_;
            return true;
        }
        for (;;) {
            if (!value(depth, diverged)) {
                return false;
            }
            if (counting) {
                ++count_;
            }
            skip_ws();
            if (at_end()) {
                return fail(JsonPathError::MALFORMED);
            }
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                ++pos_;
                return true;
            }
            return fail(JsonPathError::MALFORMED);
        }
    }

    bool hex4(std::uint32_t& out) noexcept
    {
        if (s_.size() - pos_ < 4) {
            return fail(JsonPathError::MALFORMED);
        }
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            std::uint32_t digit = 0;
            if (c >= '0' && c <= '9') {
                digit = static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                digit = static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                digit = static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                return fail(JsonPathError::MALFORMED);
            }
            out = (out << 4) | digit;
        }
        return true;
    }

    static void append_utf8(std::string* out, std::uint32_t cp)
    {
        if (out == nullptr) {
            return;
        }
        if (cp < 0x80) {
            out->push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    // One UTF-8 encoded character (RFC 3629: no overlong form, no surrogate,
    // nothing above U+10FFFF).
    bool utf8_sequence(std::string* out)
    {
        const auto byte = [this](std::size_t at) { return static_cast<unsigned char>(s_[at]); };
        const unsigned char c0 = byte(pos_);
        std::size_t extra = 0;
        unsigned char low = 0x80;
        unsigned char high = 0xBF;
        if (c0 >= 0xC2 && c0 <= 0xDF) {
            extra = 1;
        } else if (c0 == 0xE0) {
            extra = 2;
            low = 0xA0;
        } else if ((c0 >= 0xE1 && c0 <= 0xEC) || c0 == 0xEE || c0 == 0xEF) {
            extra = 2;
        } else if (c0 == 0xED) {
            extra = 2;
            high = 0x9F;
        } else if (c0 == 0xF0) {
            extra = 3;
            low = 0x90;
        } else if (c0 >= 0xF1 && c0 <= 0xF3) {
            extra = 3;
        } else if (c0 == 0xF4) {
            extra = 3;
            high = 0x8F;
        } else {
            return fail(JsonPathError::MALFORMED);
        }
        if (s_.size() - pos_ <= extra) {
            return fail(JsonPathError::MALFORMED);
        }
        for (std::size_t i = 1; i <= extra; ++i) {
            const unsigned char ci = byte(pos_ + i);
            const unsigned char lo = i == 1 ? low : static_cast<unsigned char>(0x80);
            const unsigned char hi = i == 1 ? high : static_cast<unsigned char>(0xBF);
            if (ci < lo || ci > hi) {
                return fail(JsonPathError::MALFORMED);
            }
        }
        if (out != nullptr) {
            out->append(s_.substr(pos_, extra + 1));
        }
        pos_ += extra + 1;
        return true;
    }

    // A string at pos_ (which is '"'). Decoded into `out` if given; the
    // capacity is reserved first, so the buffer is never reallocated with
    // decoded text in it.
    bool string(std::string* out)
    {
        ++pos_;  // '"'
        if (out != nullptr) {
            std::size_t end = pos_;
            while (end < s_.size() && s_[end] != '"') {
                end += s_[end] == '\\' ? 2 : 1;
            }
            out->reserve(out->size() + (std::min(end, s_.size()) - pos_));
        }
        for (;;) {
            if (at_end()) {
                return fail(JsonPathError::MALFORMED);
            }
            const auto c = static_cast<unsigned char>(peek());
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (c < 0x20) {
                return fail(JsonPathError::MALFORMED);
            }
            if (c >= 0x80) {
                if (!utf8_sequence(out)) {
                    return false;
                }
                continue;
            }
            ++pos_;
            if (c != '\\') {
                if (out != nullptr) {
                    out->push_back(static_cast<char>(c));
                }
                continue;
            }
            if (at_end()) {
                return fail(JsonPathError::MALFORMED);
            }
            const char e = s_[pos_++];
            char decoded = 0;
            switch (e) {
            case '"':
            case '\\':
            case '/':
                decoded = e;
                break;
            case 'b':
                decoded = '\b';
                break;
            case 'f':
                decoded = '\f';
                break;
            case 'n':
                decoded = '\n';
                break;
            case 'r':
                decoded = '\r';
                break;
            case 't':
                decoded = '\t';
                break;
            case 'u': {
                std::uint32_t cp = 0;
                if (!hex4(cp)) {
                    return false;
                }
                if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return fail(JsonPathError::MALFORMED);  // Lone low surrogate.
                }
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    std::uint32_t low = 0;
                    if (s_.size() - pos_ < 2 || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') {
                        return fail(JsonPathError::MALFORMED);
                    }
                    pos_ += 2;
                    if (!hex4(low)) {
                        return false;
                    }
                    if (low < 0xDC00 || low > 0xDFFF) {
                        return fail(JsonPathError::MALFORMED);
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                }
                append_utf8(out, cp);
                continue;
            }
            default:
                return fail(JsonPathError::MALFORMED);
            }
            if (out != nullptr) {
                out->push_back(decoded);
            }
        }
    }

    bool digits() noexcept
    {
        const std::size_t start = pos_;
        while (!at_end() && peek() >= '0' && peek() <= '9') {
            ++pos_;
        }
        return pos_ != start || fail(JsonPathError::MALFORMED);
    }

    bool number() noexcept
    {
        if (peek() == '-') {
            ++pos_;
        }
        if (at_end()) {
            return fail(JsonPathError::MALFORMED);
        }
        if (peek() == '0') {
            ++pos_;
        } else if (peek() >= '1' && peek() <= '9') {
            digits();
        } else {
            return fail(JsonPathError::MALFORMED);
        }
        if (!at_end() && peek() == '.') {
            ++pos_;
            if (!digits()) {
                return false;
            }
        }
        if (!at_end() && (peek() == 'e' || peek() == 'E')) {
            ++pos_;
            if (!at_end() && (peek() == '+' || peek() == '-')) {
                ++pos_;
            }
            if (!digits()) {
                return false;
            }
        }
        return true;
    }

    bool literal(std::string_view word) noexcept
    {
        if (s_.substr(pos_, word.size()) != word) {
            return fail(JsonPathError::MALFORMED);
        }
        pos_ += word.size();
        return true;
    }

    std::string_view s_;
    std::size_t pos_{0};
    std::span<const std::string> path_;
    Mode mode_;
    std::string* capture_;
    std::optional<JsonPathError> error_;
    bool found_{false};
    bool wrong_type_{false};
    std::size_t count_{0};
};

DrillError to_drill_error(JsonPathError e) noexcept
{
    switch (e) {
    case JsonPathError::MALFORMED:
        return DrillError::BODY_MALFORMED;
    case JsonPathError::TOO_DEEP:
        return DrillError::BODY_TOO_DEEP;
    case JsonPathError::TOO_LARGE:
        return DrillError::BODY_TOO_LARGE;
    case JsonPathError::NOT_FOUND:
        return DrillError::FIELD_MISSING;
    case JsonPathError::WRONG_TYPE:
        return DrillError::FIELD_TYPE_MISMATCH;
    case JsonPathError::VALUE_INVALID:
        return DrillError::FIELD_VALUE_INVALID;
    case JsonPathError::OUT_OF_MEMORY:
        return DrillError::OUT_OF_MEMORY;
    }
    return DrillError::BODY_MALFORMED;
}

// Overwrites the body and every header value of a response this drill owns.
// HttpResult only hands out a const reference, but the object itself is not
// const (it is the drill's own local), so writing through it is well defined.
void wipe_response(HttpResult& result) noexcept
{
    if (!result.has_response()) {
        return;
    }
    auto& response = const_cast<HttpResponse&>(result.response());
    secure_wipe(response.body);
    for (HttpHeader& header : response.headers) {
        secure_wipe(header.value);
    }
}

void append_json_member_name(std::string& out, std::string_view name)
{
    // Names are protocol identifiers ([A-Za-z0-9_]): no escaping needed.
    out.push_back('"');
    out.append(name);
    out.append("\":");
}

// Credentials are printable ASCII (0x21-0x7E); only '"' and '\' need escaping.
void append_json_escaped(std::string& out, std::string_view value)
{
    out.push_back('"');
    for (const char c : value) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
        }
        out.push_back(c);
    }
    out.push_back('"');
}

std::variant<std::string, ConfigError> read_identifier(const ConfigSource& source,
                                                       std::string_view key)
{
    std::optional<std::string> raw = source.get(key);
    if (!raw || raw->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{key}};
    }
    if (!is_protocol_identifier(*raw)) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key}};
    }
    return std::move(*raw);
}

// "a.b.c": 1 to max_json_path_segments protocol identifiers.
std::optional<std::vector<std::string>> parse_json_path(std::string_view text)
{
    const std::vector<std::string_view> parts = split(text, '.');
    if (parts.size() > max_json_path_segments) {
        return std::nullopt;
    }
    std::vector<std::string> path;
    for (const std::string_view part : parts) {
        if (!is_protocol_identifier(part)) {
            return std::nullopt;
        }
        path.emplace_back(part);
    }
    return path;
}

std::variant<std::vector<std::string>, ConfigError> read_json_path(const ConfigSource& source,
                                                                   std::string_view key,
                                                                   bool root_allowed)
{
    const std::optional<std::string> raw = source.get(key);
    if (!raw || raw->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{key}};
    }
    if (*raw == "$") {
        if (!root_allowed) {
            return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key}};
        }
        return std::vector<std::string>{};
    }
    std::optional<std::vector<std::string>> path = parse_json_path(*raw);
    if (!path) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key}};
    }
    return std::move(*path);
}

std::variant<DrillRestVocabulary, ConfigError> load_vocabulary(const ConfigSource& source)
{
    DrillRestVocabulary v;

    auto app = read_identifier(source, key_drill_session_app_key_field);
    if (auto* e = std::get_if<ConfigError>(&app)) {
        return *e;
    }
    v.app_key_field = std::get<std::string>(std::move(app));
    auto second = read_identifier(source, key_drill_session_secret_field);
    if (auto* e = std::get_if<ConfigError>(&second)) {
        return *e;
    }
    v.secret_field = std::get<std::string>(std::move(second));
    if (v.secret_field == v.app_key_field) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE,
                           std::string{key_drill_session_secret_field}};
    }

    if (const std::optional<std::string> raw = source.get(key_drill_session_static_fields)) {
        const ConfigError invalid{ConfigErrorKind::INVALID_VALUE,
                                  std::string{key_drill_session_static_fields}};
        const std::vector<std::string_view> pairs = split(*raw, ',');
        if (raw->empty() || pairs.size() > max_static_fields) {
            return invalid;
        }
        std::set<std::string, std::less<>> names{v.app_key_field, v.secret_field};
        for (const std::string_view pair : pairs) {
            const std::vector<std::string_view> parts = split(pair, ':');
            if (parts.size() != 2 || !is_protocol_identifier(parts[0]) ||
                !is_protocol_identifier(parts[1]) || !names.emplace(parts[0]).second) {
                return invalid;
            }
            v.static_fields.emplace_back(std::string{parts[0]}, std::string{parts[1]});
        }
    }

    auto token_path = read_json_path(source, key_drill_token_path, false);
    if (auto* e = std::get_if<ConfigError>(&token_path)) {
        return *e;
    }
    v.token_path = std::get<std::vector<std::string>>(std::move(token_path));

    const std::optional<std::string> header = source.get(key_drill_auth_header);
    if (!header || header->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{key_drill_auth_header}};
    }
    if (!is_header_token(*header)) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key_drill_auth_header}};
    }
    v.auth_header = *header;

    auto orders = read_json_path(source, key_drill_orders_array_path, true);
    if (auto* e = std::get_if<ConfigError>(&orders)) {
        return *e;
    }
    v.orders_array_path = std::get<std::vector<std::string>>(std::move(orders));
    return v;
}

DrillCredentialError to_drill_credential_error(CredentialLoadError e) noexcept
{
    switch (e) {
    case CredentialLoadError::MISSING:
        return DrillCredentialError::MISSING;
    case CredentialLoadError::INVALID:
        return DrillCredentialError::INVALID;
    case CredentialLoadError::ENVIRONMENT_ERROR:
        return DrillCredentialError::ENVIRONMENT_ERROR;
    }
    return DrillCredentialError::ENVIRONMENT_ERROR;
}

struct CredentialPair {
    Credential first;
    Credential second;
};

// Reads (and so removes) both variables before checking either.
std::variant<CredentialPair, DrillCredentialFailure> take_pair(std::string_view first,
                                                               std::string_view second) noexcept
{
    auto a = take_environment_credential(first);
    auto b = take_environment_credential(second);
    if (environment_has(first)) {
        return DrillCredentialFailure{DrillCredentialError::NOT_SCRUBBED, first};
    }
    if (environment_has(second)) {
        return DrillCredentialFailure{DrillCredentialError::NOT_SCRUBBED, second};
    }
    if (const auto* e = std::get_if<CredentialLoadError>(&a)) {
        return DrillCredentialFailure{to_drill_credential_error(*e), first};
    }
    if (const auto* e = std::get_if<CredentialLoadError>(&b)) {
        return DrillCredentialFailure{to_drill_credential_error(*e), second};
    }
    return CredentialPair{std::get<Credential>(std::move(a)), std::get<Credential>(std::move(b))};
}

class SystemDrillClock final : public DrillClock {
  public:
    std::chrono::steady_clock::time_point now() noexcept override
    {
        return std::chrono::steady_clock::now();
    }
    void sleep_for(milliseconds d) noexcept override
    {
        try {
            std::this_thread::sleep_for(d);
        } catch (...) {
        }
    }
};

milliseconds elapsed_ms(std::chrono::steady_clock::time_point from,
                        std::chrono::steady_clock::time_point to) noexcept
{
    if (to <= from) {
        return milliseconds{0};
    }
    return std::chrono::duration_cast<milliseconds>(to - from);
}

void append_field(std::string& out, std::string_view name, std::string_view value)
{
    out.push_back(' ');
    out.append(name);
    out.push_back('=');
    out.append(value);
}

void append_field(std::string& out, std::string_view name, std::uint64_t value)
{
    append_field(out, name, std::to_string(value));
}

}  // namespace

// ---------------------------------------------------------------------------
// Names
// ---------------------------------------------------------------------------

std::string_view to_string(DrillArgError v) noexcept
{
    switch (v) {
    case DrillArgError::UNKNOWN_ARGUMENT:
        return "UNKNOWN_ARGUMENT";
    case DrillArgError::MALFORMED:
        return "MALFORMED";
    case DrillArgError::DUPLICATE:
        return "DUPLICATE";
    case DrillArgError::INVALID_VALUE:
        return "INVALID_VALUE";
    case DrillArgError::INCOMPLETE:
        return "INCOMPLETE";
    case DrillArgError::NOTHING_TO_DO:
        return "NOTHING_TO_DO";
    case DrillArgError::OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    }
    return "INVALID";
}

std::string_view to_string(DrillGuardRefusal v) noexcept
{
    switch (v) {
    case DrillGuardRefusal::EXECUTE_FLAG_MISSING:
        return "EXECUTE_FLAG_MISSING";
    case DrillGuardRefusal::AUTH_ID_MISSING:
        return "AUTH_ID_MISSING";
    }
    return "INVALID";
}

std::string_view to_string(DrillCredentialError v) noexcept
{
    switch (v) {
    case DrillCredentialError::MISSING:
        return "MISSING";
    case DrillCredentialError::INVALID:
        return "INVALID";
    case DrillCredentialError::ENVIRONMENT_ERROR:
        return "ENVIRONMENT_ERROR";
    case DrillCredentialError::NOT_SCRUBBED:
        return "NOT_SCRUBBED";
    }
    return "INVALID_VALUE";
}

std::string_view to_string(JsonPathError v) noexcept
{
    switch (v) {
    case JsonPathError::MALFORMED:
        return "MALFORMED";
    case JsonPathError::TOO_DEEP:
        return "TOO_DEEP";
    case JsonPathError::TOO_LARGE:
        return "TOO_LARGE";
    case JsonPathError::NOT_FOUND:
        return "NOT_FOUND";
    case JsonPathError::WRONG_TYPE:
        return "WRONG_TYPE";
    case JsonPathError::VALUE_INVALID:
        return "VALUE_INVALID";
    case JsonPathError::OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    }
    return "INVALID";
}

std::string_view to_string(DrillStep v) noexcept
{
    switch (v) {
    case DrillStep::REST_SESSION:
        return "REST_SESSION";
    case DrillStep::REST_ORDERS:
        return "REST_ORDERS";
    case DrillStep::FEED:
        return "FEED";
    }
    return "INVALID";
}

std::string_view to_string(DrillStepResult v) noexcept
{
    switch (v) {
    case DrillStepResult::PASS:
        return "PASS";
    case DrillStepResult::FAIL:
        return "FAIL";
    case DrillStepResult::SKIPPED:
        return "SKIPPED";
    }
    return "INVALID";
}

std::string_view to_string(DrillError v) noexcept
{
    switch (v) {
    case DrillError::REQUEST_COMPOSITION_FAILED:
        return "REQUEST_COMPOSITION_FAILED";
    case DrillError::TRANSPORT_NOT_SENT:
        return "TRANSPORT_NOT_SENT";
    case DrillError::TRANSPORT_OUTCOME_UNKNOWN:
        return "TRANSPORT_OUTCOME_UNKNOWN";
    case DrillError::HTTP_STATUS_UNEXPECTED:
        return "HTTP_STATUS_UNEXPECTED";
    case DrillError::BODY_MALFORMED:
        return "BODY_MALFORMED";
    case DrillError::BODY_TOO_DEEP:
        return "BODY_TOO_DEEP";
    case DrillError::BODY_TOO_LARGE:
        return "BODY_TOO_LARGE";
    case DrillError::FIELD_MISSING:
        return "FIELD_MISSING";
    case DrillError::FIELD_TYPE_MISMATCH:
        return "FIELD_TYPE_MISMATCH";
    case DrillError::FIELD_VALUE_INVALID:
        return "FIELD_VALUE_INVALID";
    case DrillError::PREREQUISITE_FAILED:
        return "PREREQUISITE_FAILED";
    case DrillError::FEED_NOT_STARTED:
        return "FEED_NOT_STARTED";
    case DrillError::FEED_NOT_CONNECTED:
        return "FEED_NOT_CONNECTED";
    case DrillError::OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    }
    return "INVALID";
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

bool is_valid_auth_id(std::string_view id) noexcept
{
    if (id.empty() || id.size() > max_auth_id_size) {
        return false;
    }
    for (const char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool is_valid_drill_path(std::string_view path) noexcept
{
    if (path.empty() || path.size() > max_drill_path_size || path.front() != '/') {
        return false;
    }
    for (const char c : path) {
        if (c < '!' || c > '~' || c == '?' || c == '#') {
            return false;
        }
    }
    return true;
}

std::optional<DhanFeedSubscription> parse_feed_subscription(std::string_view text) noexcept
{
    try {
        const std::size_t colon = text.find(':');
        if (colon == std::string_view::npos) {
            return std::nullopt;
        }
        const std::string_view mode = text.substr(0, colon);
        DhanFeedSubscription subscription{DhanFeedMode::TICKER, {}};
        if (mode == "TICKER") {
            subscription.mode = DhanFeedMode::TICKER;
        } else if (mode == "QUOTE") {
            subscription.mode = DhanFeedMode::QUOTE;
        } else if (mode == "FULL") {
            subscription.mode = DhanFeedMode::FULL;
        } else {
            return std::nullopt;
        }
        const std::vector<std::string_view> items = split(text.substr(colon + 1), ',');
        if (items.size() > max_feed_instruments) {
            return std::nullopt;
        }
        for (const std::string_view item : items) {
            const std::vector<std::string_view> parts = split(item, ':');
            if (parts.size() != 2) {
                return std::nullopt;
            }
            const std::optional<std::uint64_t> segment = parse_unsigned(parts[0]);
            const std::optional<std::uint64_t> id = parse_unsigned(parts[1]);
            if (!segment || *segment > 255 || !id || *id > 2147483647ULL) {
                return std::nullopt;
            }
            subscription.instruments.push_back(DhanFeedInstrument{
                static_cast<std::uint8_t>(*segment), static_cast<std::int32_t>(*id)});
        }
        return subscription;
    } catch (...) {
        return std::nullopt;
    }
}

std::variant<DrillOptions, DrillArgFailure>
parse_drill_arguments(std::span<const std::string_view> args) noexcept
{
    try {
        DrillOptions o;
        std::set<std::string, std::less<>> seen;
        const std::size_t none = args.size();
        for (std::size_t i = 0; i < args.size(); ++i) {
            const std::string_view arg = args[i];
            const auto refuse = [i](DrillArgError kind, std::string_view flag) {
                return DrillArgFailure{kind, i, flag};
            };

            if (arg == flag_execute_drill) {
                if (o.execute) {
                    return refuse(DrillArgError::DUPLICATE, flag_execute_drill);
                }
                o.execute = true;
                continue;
            }
            if (!arg.starts_with("--")) {
                return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});
            }
            const std::size_t eq = arg.find('=');
            const std::string_view name = arg.substr(0, eq);
            if (name == flag_execute_drill) {
                return refuse(DrillArgError::MALFORMED, flag_execute_drill);
            }

            if (name.starts_with("--LT_")) {
                const std::string_view key = name.substr(2);
                if (eq == std::string_view::npos || !is_protocol_identifier(key)) {
                    return refuse(DrillArgError::MALFORMED, {});
                }
                if (key == key_rest_base_uri || key == key_dhan_feed_uri) {
                    return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});  // Use the named flag.
                }
                if (!seen.emplace(key).second) {
                    return refuse(DrillArgError::DUPLICATE, {});
                }
                o.config.set(std::string{key}, std::string{arg.substr(eq + 1)});
                continue;
            }

            constexpr std::string_view flags[] = {flag_auth_id,     flag_rest_base_uri,
                                                  flag_session_path, flag_orders_path,
                                                  flag_feed_uri,     flag_feed_sub_payload,
                                                  flag_feed_timeout_ms};
            const auto known = std::find(std::begin(flags), std::end(flags), name);
            if (known == std::end(flags)) {
                return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});
            }
            const std::string_view flag = *known;
            if (eq == std::string_view::npos) {
                return refuse(DrillArgError::MALFORMED, flag);
            }
            if (!seen.emplace(flag).second) {
                return refuse(DrillArgError::DUPLICATE, flag);
            }
            const std::string_view value = arg.substr(eq + 1);
            const auto invalid = [&] { return refuse(DrillArgError::INVALID_VALUE, flag); };

            if (flag == flag_auth_id) {
                if (!is_valid_auth_id(value)) {
                    return invalid();
                }
                o.auth_id = std::string{value};
            } else if (flag == flag_rest_base_uri) {
                // The base must not carry a query: the paths are appended to it.
                if (!std::holds_alternative<Endpoint>(parse_endpoint(value, Scheme::HTTPS)) ||
                    value.find('?') != std::string_view::npos) {
                    return invalid();
                }
                o.rest_base_uri = std::string{value};
                o.config.set(std::string{key_rest_base_uri}, std::string{value});
            } else if (flag == flag_session_path || flag == flag_orders_path) {
                if (!is_valid_drill_path(value)) {
                    return invalid();
                }
                (flag == flag_session_path ? o.session_path : o.orders_path) = std::string{value};
            } else if (flag == flag_feed_uri) {
                if (!std::holds_alternative<Endpoint>(parse_endpoint(value, Scheme::WSS))) {
                    return invalid();
                }
                o.feed_uri = std::string{value};
                o.config.set(std::string{key_dhan_feed_uri}, std::string{value});
            } else if (flag == flag_feed_sub_payload) {
                o.feed_subscription = parse_feed_subscription(value);
                if (!o.feed_subscription) {
                    return invalid();
                }
            } else {
                const std::optional<std::uint64_t> ms = parse_unsigned(value);
                if (!ms || *ms < static_cast<std::uint64_t>(min_feed_timeout.count()) ||
                    *ms > static_cast<std::uint64_t>(max_feed_timeout.count())) {
                    return invalid();
                }
                o.feed_timeout = milliseconds{static_cast<long long>(*ms)};
            }
        }

        const bool any_rest = o.rest_base_uri || o.session_path || o.orders_path;
        if (any_rest) {
            if (!o.rest_base_uri) {
                return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag_rest_base_uri};
            }
            if (!o.session_path) {
                return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag_session_path};
            }
            if (!o.orders_path) {
                return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag_orders_path};
            }
        }
        const bool any_feed =
            o.feed_uri || o.feed_subscription || seen.count(flag_feed_timeout_ms) != 0;
        if (any_feed) {
            if (!o.feed_uri) {
                return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag_feed_uri};
            }
            if (!o.feed_subscription) {
                return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag_feed_sub_payload};
            }
        }
        if (!any_rest && !any_feed) {
            return DrillArgFailure{DrillArgError::NOTHING_TO_DO, none, {}};
        }
        return o;
    } catch (...) {
        return DrillArgFailure{DrillArgError::OUT_OF_MEMORY, args.size(), {}};
    }
}

std::optional<DrillGuardRefusal> check_drill_guard(const DrillOptions& options) noexcept
{
    if (!options.execute) {
        return DrillGuardRefusal::EXECUTE_FLAG_MISSING;
    }
    if (!options.auth_id || !is_valid_auth_id(*options.auth_id)) {
        return DrillGuardRefusal::AUTH_ID_MISSING;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Vocabulary and credentials
// ---------------------------------------------------------------------------

std::variant<DrillRestVocabulary, ConfigError>
load_drill_rest_vocabulary(const ConfigSource& source) noexcept
{
    try {
        return load_vocabulary(source);
    } catch (...) {
        return ConfigError{ConfigErrorKind::OUT_OF_MEMORY, {}};
    }
}

std::variant<DrillRestCredentials, DrillCredentialFailure>
take_drill_rest_credentials(const DrillCredentialNames& names) noexcept
{
    auto pair = take_pair(names.rest_app_key, names.rest_secret_key);
    if (auto* f = std::get_if<DrillCredentialFailure>(&pair)) {
        return *f;
    }
    auto& p = std::get<CredentialPair>(pair);
    return DrillRestCredentials{std::move(p.first), std::move(p.second)};
}

std::variant<WinDhanFeedTransport::Credentials, DrillCredentialFailure>
take_drill_feed_credentials(const DrillCredentialNames& names) noexcept
{
    auto pair = take_pair(names.feed_client_id, names.feed_token);
    if (auto* f = std::get_if<DrillCredentialFailure>(&pair)) {
        return *f;
    }
    auto& p = std::get<CredentialPair>(pair);
    return WinDhanFeedTransport::Credentials{std::move(p.first), std::move(p.second)};
}

// ---------------------------------------------------------------------------
// JSON path reads
// ---------------------------------------------------------------------------

std::variant<std::size_t, JsonPathError>
json_array_length(std::string_view body, std::span<const std::string> path) noexcept
{
    try {
        JsonPathReader reader{body, path, JsonPathReader::Mode::COUNT, nullptr};
        if (const std::optional<JsonPathError> e = reader.run()) {
            return *e;
        }
        return reader.count();
    } catch (...) {
        return JsonPathError::OUT_OF_MEMORY;
    }
}

std::variant<Credential, JsonPathError>
json_take_credential(std::string_view body, std::span<const std::string> path) noexcept
{
    try {
        SecretString captured;
        JsonPathReader reader{body, path, JsonPathReader::Mode::CAPTURE, &captured.buffer()};
        if (const std::optional<JsonPathError> e = reader.run()) {
            return *e;
        }
        std::optional<Credential> credential = Credential::create(std::move(captured.buffer()));
        if (!credential) {
            return JsonPathError::VALUE_INVALID;
        }
        return std::move(*credential);
    } catch (...) {
        return JsonPathError::OUT_OF_MEMORY;
    }
}

// ---------------------------------------------------------------------------
// Clock and report
// ---------------------------------------------------------------------------

DrillClock& system_drill_clock() noexcept
{
    static SystemDrillClock clock;
    return clock;
}

std::string DrillStepReport::render() const
{
    std::string line = "drill";
    append_field(line, "step", to_string(step));
    append_field(line, "result", to_string(result));
    if (error) {
        append_field(line, "error", to_string(*error));
        append_field(line, "error_code", static_cast<std::uint64_t>(*error));
    }
    if (http_status) {
        append_field(line, "http_status", static_cast<std::uint64_t>(*http_status));
    }
    if (latency) {
        append_field(line, step == DrillStep::FEED ? "window_ms" : "latency_ms",
                     static_cast<std::uint64_t>(std::max<long long>(0, latency->count())));
    }
    if (order_count) {
        append_field(line, "order_count", *order_count);
    }
    if (feed) {
        append_field(line, "connected", feed->connected);
        append_field(line, "packets", feed->packets);
        append_field(line, "heartbeats", feed->heartbeats);
        append_field(line, "disconnects", feed->disconnects);
    }
    return line;
}

bool DrillReport::passed() const noexcept
{
    bool ran = false;
    for (const DrillStepReport& s : steps) {
        if (s.result == DrillStepResult::FAIL) {
            return false;
        }
        ran = ran || s.result == DrillStepResult::PASS;
    }
    return ran;
}

std::string DrillReport::render_summary() const
{
    std::uint64_t failed = 0;
    std::uint64_t skipped = 0;
    for (const DrillStepReport& s : steps) {
        failed += s.result == DrillStepResult::FAIL ? 1U : 0U;
        skipped += s.result == DrillStepResult::SKIPPED ? 1U : 0U;
    }
    std::string line = "drill";
    append_field(line, "summary", passed() ? "PASS" : "FAIL");
    append_field(line, "steps", static_cast<std::uint64_t>(steps.size()));
    append_field(line, "failed", failed);
    append_field(line, "skipped", skipped);
    return line;
}

// ---------------------------------------------------------------------------
// Drill
// ---------------------------------------------------------------------------

std::optional<SecretString>
HandshakeDrill::compose_session_body(const DrillRestVocabulary& vocabulary,
                                     const DrillRestCredentials& credentials) noexcept
{
    try {
        const std::string_view first = CredentialAccess::view(credentials.app_key);
        const std::string_view second = CredentialAccess::view(credentials.secret_key);
        // Worst case: every credential character escaped. Reserved up front so
        // the buffer is never reallocated with a credential in it.
        std::size_t size = 2 + vocabulary.app_key_field.size() + vocabulary.secret_field.size() +
                           2 * (first.size() + second.size()) + 2 * 6;
        for (const auto& [name, value] : vocabulary.static_fields) {
            size += name.size() + value.size() + 6;
        }
        SecretString body{size};
        std::string& b = body.buffer();
        b.push_back('{');
        append_json_member_name(b, vocabulary.app_key_field);
        append_json_escaped(b, first);
        b.push_back(',');
        append_json_member_name(b, vocabulary.secret_field);
        append_json_escaped(b, second);
        for (const auto& [name, value] : vocabulary.static_fields) {
            b.push_back(',');
            append_json_member_name(b, name);
            append_json_escaped(b, value);
        }
        b.push_back('}');
        return body;
    } catch (...) {
        return std::nullopt;
    }
}

DrillStepReport HandshakeDrill::run_session(const DrillRestPlan& plan, HttpTransportPort& rest,
                                            const DrillRestCredentials& credentials,
                                            DrillClock& clock,
                                            std::optional<Credential>& token) noexcept
{
    DrillStepReport report{DrillStep::REST_SESSION, DrillStepResult::FAIL, {}, {}, {}, {}, {}};
    HttpRequest request{{}, HttpMethod::POST, {}, {}, {}};
    try {
        std::optional<SecretString> body = compose_session_body(plan.vocabulary, credentials);
        if (!body) {
            report.error = DrillError::REQUEST_COMPOSITION_FAILED;
            return report;
        }
        request.operation = std::string{drill_operation_session};
        request.target = plan.session_target;
        request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
        request.body.reserve(body->view().size());
        request.body.append(body->view());

        const auto start = clock.now();
        HttpResult result = rest.send(request);
        report.latency = elapsed_ms(start, clock.now());
        secure_wipe(request.body);

        if (!result.has_response()) {
            report.error = result.failure() == TransportFailure::NOT_SENT
                               ? DrillError::TRANSPORT_NOT_SENT
                               : DrillError::TRANSPORT_OUTCOME_UNKNOWN;
            return report;
        }
        report.http_status = result.response().status;
        if (result.response().status != http_ok) {
            wipe_response(result);
            report.error = DrillError::HTTP_STATUS_UNEXPECTED;
            return report;
        }
        auto taken = json_take_credential(result.response().body, plan.vocabulary.token_path);
        wipe_response(result);
        if (const auto* e = std::get_if<JsonPathError>(&taken)) {
            report.error = to_drill_error(*e);
            return report;
        }
        token.emplace(std::get<Credential>(std::move(taken)));
        report.result = DrillStepResult::PASS;
        return report;
    } catch (...) {
        secure_wipe(request.body);
        report.result = DrillStepResult::FAIL;
        report.error = DrillError::OUT_OF_MEMORY;
        return report;
    }
}

DrillStepReport HandshakeDrill::run_orders(const DrillRestPlan& plan, HttpTransportPort& rest,
                                           const Credential& token, DrillClock& clock) noexcept
{
    DrillStepReport report{DrillStep::REST_ORDERS, DrillStepResult::FAIL, {}, {}, {}, {}, {}};
    HttpRequest request{{}, HttpMethod::GET, {}, {}, {}};
    const auto wipe_token = [&request] {
        for (HttpHeader& header : request.headers) {
            secure_wipe(header.value);
        }
    };
    try {
        request.operation = std::string{drill_operation_orders};
        request.target = plan.orders_target;
        // The token goes straight into the header's reserved buffer: no
        // intermediate copy.
        HttpHeader& header = request.headers.emplace_back();
        header.name = plan.vocabulary.auth_header;
        const std::string_view value = CredentialAccess::view(token);
        header.value.reserve(value.size());
        header.value.append(value);

        const auto start = clock.now();
        HttpResult result = rest.send(request);
        report.latency = elapsed_ms(start, clock.now());
        wipe_token();

        if (!result.has_response()) {
            report.error = result.failure() == TransportFailure::NOT_SENT
                               ? DrillError::TRANSPORT_NOT_SENT
                               : DrillError::TRANSPORT_OUTCOME_UNKNOWN;
            return report;
        }
        report.http_status = result.response().status;
        if (result.response().status != http_ok) {
            wipe_response(result);
            report.error = DrillError::HTTP_STATUS_UNEXPECTED;
            return report;
        }
        const auto length =
            json_array_length(result.response().body, plan.vocabulary.orders_array_path);
        wipe_response(result);
        if (const auto* e = std::get_if<JsonPathError>(&length)) {
            report.error = to_drill_error(*e);
            return report;
        }
        report.order_count = static_cast<std::uint64_t>(std::get<std::size_t>(length));
        report.result = DrillStepResult::PASS;
        return report;
    } catch (...) {
        wipe_token();
        report.result = DrillStepResult::FAIL;
        report.error = DrillError::OUT_OF_MEMORY;
        return report;
    }
}

DrillStepReport HandshakeDrill::run_feed(const DrillFeedPlan& plan, DhanFeedTransportPort& feed,
                                         DrillClock& clock) noexcept
{
    DrillStepReport report{DrillStep::FEED, DrillStepResult::FAIL, {}, {}, {}, {}, {}};
    DrillFeedCounts counts;
    const auto tally = [&counts](const DhanFeedFrame& frame) {
        switch (frame.kind) {
        case DhanFeedFrameKind::CONNECTED:
            ++counts.connected;
            break;
        case DhanFeedFrameKind::PACKET:
            ++counts.packets;
            break;
        case DhanFeedFrameKind::HEARTBEAT:
            ++counts.heartbeats;
            break;
        case DhanFeedFrameKind::DISCONNECTED:
            ++counts.disconnects;
            break;
        }
    };

    if (feed.open(plan.subscription) != DhanFeedOpenStatus::STARTED) {
        report.error = DrillError::FEED_NOT_STARTED;
        return report;
    }
    const auto start = clock.now();
    const auto deadline = start + plan.timeout;
    for (;;) {
        const auto now = clock.now();
        if (now >= deadline) {
            break;
        }
        if (std::optional<DhanFeedFrame> frame = feed.poll()) {
            tally(*frame);
            continue;
        }
        const milliseconds remaining = std::chrono::duration_cast<milliseconds>(deadline - now);
        clock.sleep_for(std::clamp(remaining, milliseconds{1}, feed_poll_interval));
    }
    report.latency = elapsed_ms(start, clock.now());
    feed.close();
    for (std::size_t i = 0; i < max_drain_frames; ++i) {
        std::optional<DhanFeedFrame> frame = feed.poll();
        if (!frame) {
            break;
        }
        tally(*frame);
    }
    report.feed = counts;
    if (counts.connected == 0) {
        report.error = DrillError::FEED_NOT_CONNECTED;
        return report;
    }
    report.result = DrillStepResult::PASS;
    return report;
}

DrillReport HandshakeDrill::run(const DrillPlan& plan, HttpTransportPort* rest,
                                const DrillRestCredentials* credentials,
                                DhanFeedTransportPort* feed, DrillClock& clock) noexcept
{
    DrillReport report;
    try {
        report.steps.reserve(3);
    } catch (...) {
        return report;  // Nothing ran; passed() is false.
    }
    const auto prerequisite = [](DrillStep step, DrillStepResult result) {
        return DrillStepReport{step, result, DrillError::PREREQUISITE_FAILED, {}, {}, {}, {}};
    };
    if (plan.rest) {
        if (rest == nullptr || credentials == nullptr) {
            report.steps.push_back(prerequisite(DrillStep::REST_SESSION, DrillStepResult::FAIL));
            report.steps.push_back(prerequisite(DrillStep::REST_ORDERS, DrillStepResult::SKIPPED));
        } else {
            std::optional<Credential> token;
            report.steps.push_back(run_session(*plan.rest, *rest, *credentials, clock, token));
            if (report.steps.back().result == DrillStepResult::PASS && token) {
                report.steps.push_back(run_orders(*plan.rest, *rest, *token, clock));
            } else {
                report.steps.push_back(
                    prerequisite(DrillStep::REST_ORDERS, DrillStepResult::SKIPPED));
            }
        }
    }
    if (plan.feed) {
        if (feed == nullptr) {
            report.steps.push_back(prerequisite(DrillStep::FEED, DrillStepResult::FAIL));
        } else {
            report.steps.push_back(run_feed(*plan.feed, *feed, clock));
        }
    }
    return report;
}

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

std::string_view drill_usage() noexcept
{
    return "usage: live_handshake_drill --execute-drill --auth-id=<gate id> [REST] [FEED] "
           "[--LT_KEY=value ...]\n"
           "  REST: --rest-base-uri=<https base URI> --session-path=</path> --orders-path=</path>\n"
           "  FEED: --feed-uri=<wss URI> --feed-sub-payload=<MODE:segment:id[,segment:id...]>"
           " [--feed-timeout-ms=<100..60000>]\n"
           "Credentials come only from the environment variables DRILL_REST_APP_KEY,\n"
           "DRILL_REST_SECRET_KEY, DRILL_FEED_TOKEN, and DRILL_FEED_CLIENT_ID; each is\n"
           "removed once read. Limits (LT_*), the REST vocabulary (LT_DRILL_*), and the feed\n"
           "vocabulary (LT_DHAN_*) come from --LT_KEY=value or the environment, with no\n"
           "defaults. Running against a real endpoint needs its own Gate 0 (ADR-0005 H11).";
}

namespace {

std::string refusal(std::string_view what, std::string_view kind)
{
    std::string line = "drill refused:";
    append_field(line, what, kind);
    return line;
}

int config_failure(DrillEnvironment& environment, const ConfigError& error)
{
    std::string line = refusal("config_error", to_string(error.kind));
    if (!error.key.empty()) {
        append_field(line, "key", error.key);
    }
    environment.err(line);
    return drill_exit_setup_failed;
}

int credential_failure(DrillEnvironment& environment, const DrillCredentialFailure& failure)
{
    std::string line = refusal("credential_error", to_string(failure.kind));
    append_field(line, "variable", failure.variable);
    environment.err(line);
    return drill_exit_setup_failed;
}

int startup_failure(DrillEnvironment& environment, std::string_view transport,
                    const StartupError& error)
{
    std::string line = refusal("startup_error", to_string(error.kind));
    append_field(line, "transport", transport);
    append_field(line, "os_error", static_cast<std::uint64_t>(error.os_error));
    environment.err(line);
    return drill_exit_setup_failed;
}

// "<base><path>" must be an https URI of the base origin under the base path.
std::optional<std::string> compose_target(const RestConfig& config, std::string_view base,
                                          std::string_view path)
{
    std::string target{base};
    target.append(path);
    const EndpointResult parsed = parse_endpoint(target, Scheme::HTTPS);
    const auto* endpoint = std::get_if<Endpoint>(&parsed);
    if (endpoint == nullptr || !same_origin(*endpoint, config.base) ||
        !endpoint->path_and_query.starts_with(config.base.path_and_query)) {
        return std::nullopt;
    }
    return target;
}

int run_cli(std::span<const std::string_view> args, DrillEnvironment& environment)
{
    auto parsed = parse_drill_arguments(args);
    if (const auto* failure = std::get_if<DrillArgFailure>(&parsed)) {
        std::string line = refusal("argument_error", to_string(failure->kind));
        if (failure->argument < args.size()) {
            append_field(line, "argument", static_cast<std::uint64_t>(failure->argument + 1));
        }
        if (!failure->flag.empty()) {
            append_field(line, "flag", failure->flag);
        }
        environment.err(line);
        environment.err(drill_usage());
        return drill_exit_refused;
    }
    const DrillOptions& options = std::get<DrillOptions>(parsed);
    if (const std::optional<DrillGuardRefusal> refused = check_drill_guard(options)) {
        environment.err(refusal("guard", to_string(*refused)));
        environment.err(drill_usage());
        return drill_exit_refused;
    }

    // Configuration first: nothing is read from the environment's credential
    // variables and no transport is created while any value is wrong.
    const LayeredConfigSource source{options.config, environment.configuration()};
    DrillPlan plan;
    std::optional<RestConfig> rest_config;
    std::optional<StreamConfig> feed_config;
    std::optional<DhanVocabulary> dhan_vocabulary;
    if (options.rest_enabled()) {
        auto loaded = load_rest_config(source);
        if (const auto* e = std::get_if<ConfigError>(&loaded)) {
            return config_failure(environment, *e);
        }
        rest_config = std::get<RestConfig>(std::move(loaded));
        auto vocabulary = load_drill_rest_vocabulary(source);
        if (const auto* e = std::get_if<ConfigError>(&vocabulary)) {
            return config_failure(environment, *e);
        }
        std::optional<std::string> session =
            compose_target(*rest_config, *options.rest_base_uri, *options.session_path);
        if (!session) {
            return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                           std::string{flag_session_path}});
        }
        std::optional<std::string> orders =
            compose_target(*rest_config, *options.rest_base_uri, *options.orders_path);
        if (!orders) {
            return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                           std::string{flag_orders_path}});
        }
        plan.rest = DrillRestPlan{std::move(*session), std::move(*orders),
                                  std::get<DrillRestVocabulary>(std::move(vocabulary))};
    }
    if (options.feed_enabled()) {
        auto loaded = load_stream_config(source, key_dhan_feed_uri);
        if (const auto* e = std::get_if<ConfigError>(&loaded)) {
            return config_failure(environment, *e);
        }
        feed_config = std::get<StreamConfig>(std::move(loaded));
        auto vocabulary = load_dhan_vocabulary(source);
        if (const auto* e = std::get_if<ConfigError>(&vocabulary)) {
            return config_failure(environment, *e);
        }
        dhan_vocabulary = std::get<DhanVocabulary>(std::move(vocabulary));
        if (!DhanFeedProtocol{*dhan_vocabulary}.encode(*options.feed_subscription)) {
            return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                           std::string{flag_feed_sub_payload}});
        }
        plan.feed = DrillFeedPlan{*options.feed_subscription, options.feed_timeout};
    }

    std::optional<DrillRestCredentials> rest_credentials;
    if (plan.rest) {
        auto taken = environment.take_rest_credentials();
        if (const auto* f = std::get_if<DrillCredentialFailure>(&taken)) {
            return credential_failure(environment, *f);
        }
        rest_credentials.emplace(std::get<DrillRestCredentials>(std::move(taken)));
    }
    std::optional<WinDhanFeedTransport::Credentials> feed_credentials;
    if (plan.feed) {
        auto taken = environment.take_feed_credentials();
        if (const auto* f = std::get_if<DrillCredentialFailure>(&taken)) {
            return credential_failure(environment, *f);
        }
        feed_credentials.emplace(std::get<WinDhanFeedTransport::Credentials>(std::move(taken)));
    }

    std::unique_ptr<HttpTransportPort> rest;
    if (plan.rest) {
        auto made = environment.make_rest_transport(*rest_config);
        if (const auto* e = std::get_if<StartupError>(&made)) {
            return startup_failure(environment, "REST", *e);
        }
        rest = std::get<std::unique_ptr<HttpTransportPort>>(std::move(made));
    }
    std::unique_ptr<DhanFeedTransportPort> feed;
    if (plan.feed) {
        auto made = environment.make_feed_transport(*feed_config, std::move(*dhan_vocabulary),
                                                    std::move(*feed_credentials));
        if (const auto* e = std::get_if<StartupError>(&made)) {
            return startup_failure(environment, "FEED", *e);
        }
        feed = std::get<std::unique_ptr<DhanFeedTransportPort>>(std::move(made));
    }

    const DrillReport report =
        HandshakeDrill::run(plan, rest.get(), rest_credentials ? &*rest_credentials : nullptr,
                            feed.get(), environment.clock());
    for (const DrillStepReport& step : report.steps) {
        environment.out(step.render());
    }
    environment.out(report.render_summary());
    return report.passed() ? drill_exit_pass : drill_exit_step_failed;
}

}  // namespace

int run_drill_cli(std::span<const std::string_view> args, DrillEnvironment& environment) noexcept
{
    try {
        return run_cli(args, environment);
    } catch (...) {
        environment.err("drill refused: error=OUT_OF_MEMORY");
        return drill_exit_setup_failed;
    }
}

}  // namespace live_transport
