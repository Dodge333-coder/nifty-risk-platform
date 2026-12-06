#include <live_transport/canary_drill.hpp>

#include <algorithm>
#include <set>

namespace live_transport {

using std::chrono::milliseconds;
using trading_platform::adapters::HttpHeader;
using trading_platform::adapters::HttpMethod;
using trading_platform::adapters::HttpRequest;
using trading_platform::adapters::HttpResponse;
using trading_platform::adapters::HttpResult;
using trading_platform::adapters::HttpTransportPort;
using trading_platform::adapters::TransportFailure;

namespace {

constexpr std::uint16_t http_ok = 200;
constexpr std::uint64_t tag_suffix_modulus = 100000000000000ULL;  // 10^14
constexpr std::size_t max_order_id_size = 64;
constexpr std::size_t max_integer_digits = 18;

// 1 to max_digits decimal digits, nothing else (no sign, no space).
std::optional<std::uint64_t> parse_digits(std::string_view text, std::size_t max_digits) noexcept
{
    if (text.empty() || text.size() > max_digits) {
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

bool is_order_id_text(std::string_view text) noexcept
{
    if (text.empty() || text.size() > max_order_id_size) {
        return false;
    }
    for (const char c : text) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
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
// Strict JSON document (RFC 8259), bounded in size and depth
// ---------------------------------------------------------------------------

struct JsonNode {
    enum class Kind : std::uint8_t { NUL, BOOLEAN, NUMBER, STRING, ARRAY, OBJECT };

    Kind kind{Kind::NUL};
    std::string text;                // NUMBER: the literal; STRING: the decoded value.
    std::vector<std::string> names;  // OBJECT member names, parallel to children.
    std::vector<JsonNode> children;  // ARRAY elements or OBJECT member values.

    [[nodiscard]] const JsonNode* member(std::string_view name) const noexcept
    {
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (names[i] == name) {
                return &children[i];
            }
        }
        return nullptr;
    }
};

class JsonDomParser {
  public:
    explicit JsonDomParser(std::string_view text) noexcept : s_{text} {}

    // Throws std::bad_alloc only.
    std::variant<JsonNode, JsonPathError> run()
    {
        if (s_.size() > max_response_body_bytes) {
            return JsonPathError::TOO_LARGE;
        }
        JsonNode root;
        if (!value(root, 0)) {
            return error_.value_or(JsonPathError::MALFORMED);
        }
        skip_ws();
        if (pos_ != s_.size()) {
            return JsonPathError::MALFORMED;
        }
        return root;
    }

  private:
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

    bool value(JsonNode& out, std::size_t depth)
    {
        skip_ws();
        if (at_end()) {
            return fail(JsonPathError::MALFORMED);
        }
        const char c = peek();
        if (c == '{') {
            out.kind = JsonNode::Kind::OBJECT;
            return object(out, depth + 1);
        }
        if (c == '[') {
            out.kind = JsonNode::Kind::ARRAY;
            return array(out, depth + 1);
        }
        if (c == '"') {
            out.kind = JsonNode::Kind::STRING;
            return string(out.text);
        }
        if (c == 't' || c == 'f') {
            out.kind = JsonNode::Kind::BOOLEAN;
            return literal(c == 't' ? "true" : "false");
        }
        if (c == 'n') {
            out.kind = JsonNode::Kind::NUL;
            return literal("null");
        }
        out.kind = JsonNode::Kind::NUMBER;
        return number(out.text);
    }

    bool object(JsonNode& out, std::size_t depth)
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
        std::set<std::string, std::less<>> seen;
        for (;;) {
            skip_ws();
            if (at_end() || peek() != '"') {
                return fail(JsonPathError::MALFORMED);
            }
            std::string name;
            if (!string(name)) {
                return false;
            }
            if (!seen.insert(name).second) {
                return fail(JsonPathError::MALFORMED);  // Duplicate member name.
            }
            skip_ws();
            if (at_end() || peek() != ':') {
                return fail(JsonPathError::MALFORMED);
            }
            ++pos_;
            out.names.push_back(std::move(name));
            out.children.emplace_back();
            if (!value(out.children.back(), depth)) {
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

    bool array(JsonNode& out, std::size_t depth)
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
            out.children.emplace_back();
            if (!value(out.children.back(), depth)) {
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

    static void append_utf8(std::string& out, std::uint32_t cp)
    {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    // One UTF-8 encoded character (RFC 3629: no overlong form, no surrogate,
    // nothing above U+10FFFF).
    bool utf8_sequence(std::string& out)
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
        out.append(s_.substr(pos_, extra + 1));
        pos_ += extra + 1;
        return true;
    }

    bool string(std::string& out)
    {
        ++pos_;  // '"'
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
                out.push_back(static_cast<char>(c));
                continue;
            }
            if (at_end()) {
                return fail(JsonPathError::MALFORMED);
            }
            const char e = s_[pos_++];
            switch (e) {
            case '"':
            case '\\':
            case '/':
                out.push_back(e);
                break;
            case 'b':
                out.push_back('\b');
                break;
            case 'f':
                out.push_back('\f');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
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
                break;
            }
            default:
                return fail(JsonPathError::MALFORMED);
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

    bool number(std::string& out)
    {
        const std::size_t start = pos_;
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
        out.assign(s_.substr(start, pos_ - start));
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
    std::optional<JsonPathError> error_;
};

const JsonNode* at_path(const JsonNode& root, std::span<const std::string> path) noexcept
{
    const JsonNode* node = &root;
    for (const std::string& name : path) {
        // An all-digit step into an array picks that element ("BalanceList.0").
        if (node->kind == JsonNode::Kind::ARRAY && !name.empty() && name.size() <= 6 &&
            std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            std::size_t index = 0;
            for (const char c : name) {
                index = index * 10 + static_cast<std::size_t>(c - '0');
            }
            if (index >= node->children.size()) {
                return nullptr;
            }
            node = &node->children[index];
            continue;
        }
        if (node->kind != JsonNode::Kind::OBJECT) {
            return nullptr;
        }
        node = node->member(name);
        if (node == nullptr) {
            return nullptr;
        }
    }
    return node;
}

std::variant<CanaryOrderId, JsonPathError> order_id_of(const JsonNode& node)
{
    if (node.kind == JsonNode::Kind::STRING) {
        if (!is_order_id_text(node.text)) {
            return JsonPathError::VALUE_INVALID;
        }
        return CanaryOrderId{node.text, false};
    }
    if (node.kind == JsonNode::Kind::NUMBER) {
        if (!parse_digits(node.text, max_integer_digits)) {
            return JsonPathError::VALUE_INVALID;  // Negative, fractional, or too long.
        }
        return CanaryOrderId{node.text, true};
    }
    return JsonPathError::WRONG_TYPE;
}

// A non-negative integer given as a JSON number or a string of digits.
std::variant<std::uint64_t, JsonPathError> quantity_of(const JsonNode& node)
{
    if (node.kind != JsonNode::Kind::NUMBER && node.kind != JsonNode::Kind::STRING) {
        return JsonPathError::WRONG_TYPE;
    }
    const std::optional<std::uint64_t> value = parse_digits(node.text, max_integer_digits);
    if (!value) {
        return JsonPathError::VALUE_INVALID;
    }
    return *value;
}

bool listed(const std::vector<std::string>& values, std::string_view v) noexcept
{
    return std::find(values.begin(), values.end(), v) != values.end();
}

CanaryError to_canary_error(JsonPathError e) noexcept
{
    switch (e) {
    case JsonPathError::MALFORMED:
        return CanaryError::BODY_MALFORMED;
    case JsonPathError::TOO_DEEP:
        return CanaryError::BODY_TOO_DEEP;
    case JsonPathError::TOO_LARGE:
        return CanaryError::BODY_TOO_LARGE;
    case JsonPathError::NOT_FOUND:
        return CanaryError::FIELD_MISSING;
    case JsonPathError::WRONG_TYPE:
        return CanaryError::FIELD_TYPE_MISMATCH;
    case JsonPathError::VALUE_INVALID:
        return CanaryError::FIELD_VALUE_INVALID;
    case JsonPathError::OUT_OF_MEMORY:
        return CanaryError::OUT_OF_MEMORY;
    }
    return CanaryError::BODY_MALFORMED;
}

CanaryError to_canary_error(TransportFailure f) noexcept
{
    return f == TransportFailure::NOT_SENT ? CanaryError::TRANSPORT_NOT_SENT
                                           : CanaryError::TRANSPORT_OUTCOME_UNKNOWN;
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

void append_member_name(std::string& out, std::string_view name)
{
    // Names are protocol identifiers ([A-Za-z0-9_]): no escaping needed.
    out.push_back('"');
    out.append(name);
    out.append("\":");
}

// Values written here are protocol identifiers, order tags, or order ids:
// none needs escaping.
void append_quoted(std::string& out, std::string_view value)
{
    out.push_back('"');
    out.append(value);
    out.push_back('"');
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

ConfigError missing(std::string_view key)
{
    return ConfigError{ConfigErrorKind::MISSING, std::string{key}};
}

ConfigError invalid(std::string_view key)
{
    return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key}};
}

std::variant<std::string, ConfigError> read_identifier(const ConfigSource& source,
                                                       std::string_view key)
{
    std::optional<std::string> raw = source.get(key);
    if (!raw || raw->empty()) {
        return missing(key);
    }
    if (!is_protocol_identifier(*raw)) {
        return invalid(key);
    }
    return std::move(*raw);
}

std::variant<std::vector<std::string>, ConfigError> read_identifier_list(const ConfigSource& source,
                                                                         std::string_view key)
{
    const std::optional<std::string> raw = source.get(key);
    if (!raw || raw->empty()) {
        return missing(key);
    }
    const std::vector<std::string_view> parts = split(*raw, ',');
    if (parts.size() > max_canary_status_values) {
        return invalid(key);
    }
    std::vector<std::string> values;
    for (const std::string_view part : parts) {
        if (!is_protocol_identifier(part) || listed(values, part)) {
            return invalid(key);
        }
        values.emplace_back(part);
    }
    return values;
}

// "a.b.c": 1 to max_json_path_segments protocol identifiers.
std::variant<std::vector<std::string>, ConfigError> read_json_path(const ConfigSource& source,
                                                                   std::string_view key)
{
    const std::optional<std::string> raw = source.get(key);
    if (!raw || raw->empty()) {
        return missing(key);
    }
    const std::vector<std::string_view> parts = split(*raw, '.');
    if (parts.size() > max_json_path_segments) {
        return invalid(key);
    }
    std::vector<std::string> path;
    for (const std::string_view part : parts) {
        if (!is_protocol_identifier(part)) {
            return invalid(key);
        }
        path.emplace_back(part);
    }
    return path;
}

std::variant<milliseconds, ConfigError> read_ms(const ConfigSource& source, std::string_view key,
                                                std::uint32_t min, std::uint32_t max)
{
    const std::optional<std::string> raw = source.get(key);
    if (!raw || raw->empty()) {
        return missing(key);
    }
    const std::optional<std::uint64_t> value = parse_digits(*raw, 10);
    if (!value) {
        return ConfigError{ConfigErrorKind::NOT_A_NUMBER, std::string{key}};
    }
    if (*value < min || *value > max) {
        return ConfigError{ConfigErrorKind::OUT_OF_RANGE, std::string{key}};
    }
    return milliseconds{static_cast<long long>(*value)};
}

// "name:value,..."; names are new protocol identifiers (added to `names`).
// Values are protocol identifiers, or decimal digits when `numbers`.
std::optional<ConfigError> read_static_pairs(const ConfigSource& source, std::string_view key,
                                             bool numbers,
                                             std::set<std::string, std::less<>>& names,
                                             std::vector<std::pair<std::string, std::string>>& out)
{
    const std::optional<std::string> raw = source.get(key);
    if (!raw) {
        return std::nullopt;  // Optional.
    }
    if (raw->empty()) {
        return invalid(key);
    }
    for (const std::string_view pair : split(*raw, ',')) {
        const std::vector<std::string_view> parts = split(pair, ':');
        if (parts.size() != 2 || !is_protocol_identifier(parts[0]) ||
            !names.emplace(parts[0]).second) {
            return invalid(key);
        }
        const bool value_ok = numbers ? parse_digits(parts[1], max_integer_digits).has_value()
                                      : is_protocol_identifier(parts[1]);
        if (!value_ok) {
            return invalid(key);
        }
        out.emplace_back(std::string{parts[0]}, std::string{parts[1]});
    }
    return std::nullopt;
}

std::variant<CanaryVocabulary, ConfigError> load_vocabulary(const ConfigSource& source)
{
    CanaryVocabulary v;
#define LT_CANARY_READ(member, key)                                                                \
    do {                                                                                           \
        auto read = read_identifier(source, key);                                                  \
        if (auto* e = std::get_if<ConfigError>(&read)) {                                           \
            return *e;                                                                             \
        }                                                                                          \
        v.member = std::get<std::string>(std::move(read));                                         \
    } while (false)

    LT_CANARY_READ(instrument_field, key_canary_place_instrument_field);
    LT_CANARY_READ(quantity_field, key_canary_place_quantity_field);
    LT_CANARY_READ(limit_price_field, key_canary_place_limit_price_field);
    LT_CANARY_READ(side_field, key_canary_place_side_field);
    LT_CANARY_READ(side_buy_value, key_canary_place_side_buy_value);
    LT_CANARY_READ(tag_field, key_canary_place_tag_field);
    LT_CANARY_READ(cancel_order_id_param, key_canary_cancel_order_id_param);
    LT_CANARY_READ(book_tag_field, key_canary_book_tag_field);
    LT_CANARY_READ(book_order_id_field, key_canary_book_order_id_field);
    LT_CANARY_READ(book_status_field, key_canary_book_status_field);
    LT_CANARY_READ(book_filled_field, key_canary_book_filled_field);
    LT_CANARY_READ(tag_prefix, key_canary_tag_prefix);
#undef LT_CANARY_READ

    // The placement members are pairwise distinct, static ones included.
    std::set<std::string, std::less<>> names;
    const std::pair<const std::string*, std::string_view> fields[] = {
        {&v.instrument_field, key_canary_place_instrument_field},
        {&v.quantity_field, key_canary_place_quantity_field},
        {&v.limit_price_field, key_canary_place_limit_price_field},
        {&v.side_field, key_canary_place_side_field},
        {&v.tag_field, key_canary_place_tag_field},
    };
    for (const auto& [name, key] : fields) {
        if (!names.insert(*name).second) {
            return invalid(key);
        }
    }
    if (auto e = read_static_pairs(source, key_canary_place_static_strings, false, names,
                                   v.static_strings)) {
        return *e;
    }
    if (auto e = read_static_pairs(source, key_canary_place_static_numbers, true, names,
                                   v.static_numbers)) {
        return *e;
    }
    if (v.static_strings.size() + v.static_numbers.size() > max_canary_static_fields) {
        return invalid(key_canary_place_static_numbers);
    }

    auto id_path = read_json_path(source, key_canary_place_order_id_path);
    if (auto* e = std::get_if<ConfigError>(&id_path)) {
        return *e;
    }
    v.order_id_path = std::get<std::vector<std::string>>(std::move(id_path));

    const std::optional<std::string> method = source.get(key_canary_cancel_method);
    if (!method || method->empty()) {
        return missing(key_canary_cancel_method);
    }
    if (*method == "DELETE") {
        v.cancel_method = HttpMethod::DELETE_;
    } else if (*method == "POST") {
        v.cancel_method = HttpMethod::POST;
    } else if (*method == "PUT") {
        v.cancel_method = HttpMethod::PUT;
    } else {
        return invalid(key_canary_cancel_method);
    }
    if (source.get(key_canary_cancel_tag_param)) {
        auto tag_param = read_identifier(source, key_canary_cancel_tag_param);
        if (auto* e = std::get_if<ConfigError>(&tag_param)) {
            return *e;
        }
        v.cancel_tag_param = std::get<std::string>(std::move(tag_param));
        if (*v.cancel_tag_param == v.cancel_order_id_param) {
            return invalid(key_canary_cancel_tag_param);
        }
    }
    std::set<std::string, std::less<>> cancel_names{v.cancel_order_id_param};
    if (v.cancel_tag_param) {
        cancel_names.insert(*v.cancel_tag_param);
    }
    if (auto e = read_static_pairs(source, key_canary_cancel_static_params, false, cancel_names,
                                   v.cancel_static_params)) {
        return *e;
    }

    std::set<std::string, std::less<>> book{v.book_tag_field};
    if (!book.insert(v.book_order_id_field).second) {
        return invalid(key_canary_book_order_id_field);
    }
    if (!book.insert(v.book_status_field).second) {
        return invalid(key_canary_book_status_field);
    }
    if (!book.insert(v.book_filled_field).second) {
        return invalid(key_canary_book_filled_field);
    }

    // Status lists: each 1..max values, pairwise disjoint.
    std::set<std::string, std::less<>> statuses;
    const std::pair<std::vector<std::string>*, std::string_view> lists[] = {
        {&v.status_open, key_canary_status_open},
        {&v.status_cancelled, key_canary_status_cancelled},
        {&v.status_rejected, key_canary_status_rejected},
        {&v.status_filled, key_canary_status_filled},
    };
    for (const auto& [list, key] : lists) {
        auto read = read_identifier_list(source, key);
        if (auto* e = std::get_if<ConfigError>(&read)) {
            return *e;
        }
        *list = std::get<std::vector<std::string>>(std::move(read));
        for (const std::string& s : *list) {
            if (!statuses.insert(s).second) {
                return invalid(key);
            }
        }
    }

    if (v.tag_prefix.size() > max_canary_tag_prefix) {
        return invalid(key_canary_tag_prefix);
    }

    auto interval = read_ms(source, key_canary_poll_interval_ms, min_canary_poll_interval_ms,
                            max_canary_poll_interval_ms);
    if (auto* e = std::get_if<ConfigError>(&interval)) {
        return *e;
    }
    v.poll_interval = std::get<milliseconds>(interval);
    auto timeout = read_ms(source, key_canary_state_timeout_ms, min_canary_state_timeout_ms,
                           max_canary_state_timeout_ms);
    if (auto* e = std::get_if<ConfigError>(&timeout)) {
        return *e;
    }
    v.state_timeout = std::get<milliseconds>(timeout);
    if (v.state_timeout < v.poll_interval) {
        return ConfigError{ConfigErrorKind::OUT_OF_RANGE, std::string{key_canary_state_timeout_ms}};
    }
    return v;
}

}  // namespace

// ---------------------------------------------------------------------------
// Envelope
// ---------------------------------------------------------------------------

std::optional<std::uint64_t> parse_price_paise(std::string_view text) noexcept
{
    const std::size_t dot = text.find('.');
    const std::string_view whole = text.substr(0, dot);
    std::string_view fraction;
    if (dot != std::string_view::npos) {
        fraction = text.substr(dot + 1);
        if (fraction.empty() || fraction.size() > 2) {
            return std::nullopt;
        }
    }
    const std::optional<std::uint64_t> rupees = parse_digits(whole, 5);
    if (!rupees) {
        return std::nullopt;
    }
    std::uint64_t paise = *rupees * 100;
    if (!fraction.empty()) {
        const std::optional<std::uint64_t> f = parse_digits(fraction, 2);
        if (!f) {
            return std::nullopt;
        }
        paise += fraction.size() == 1 ? *f * 10 : *f;
    }
    if (paise == 0) {
        return std::nullopt;
    }
    return paise;
}

std::string format_paise(std::uint64_t paise)
{
    std::string text = std::to_string(paise / 100);
    const std::uint64_t cents = paise % 100;
    text.push_back('.');
    text.push_back(static_cast<char>('0' + cents / 10));
    text.push_back(static_cast<char>('0' + cents % 10));
    return text;
}

std::variant<CanaryEnvelope, CanaryEnvelopeRefusal>
check_canary_envelope(const CanaryOrderParameters& p) noexcept
{
    if (p.instrument_id == 0 || p.instrument_id > canary_max_instrument_id) {
        return CanaryEnvelopeRefusal::INSTRUMENT_INVALID;
    }
    if (p.lot_size == 0 || p.lot_size > canary_max_lot_size) {
        return CanaryEnvelopeRefusal::LOT_SIZE_INVALID;
    }
    if (p.tick_paise == 0 || p.tick_paise > canary_max_price_paise) {
        return CanaryEnvelopeRefusal::TICK_INVALID;
    }
    if (p.best_bid_paise == 0 || p.best_bid_paise > canary_max_price_paise || p.limit_paise == 0 ||
        p.limit_paise > canary_max_price_paise) {
        return CanaryEnvelopeRefusal::PRICE_INVALID;
    }
    if (p.limit_paise % p.tick_paise != 0) {
        return CanaryEnvelopeRefusal::LIMIT_NOT_ON_TICK;
    }
    if (p.limit_paise >= p.best_bid_paise) {
        return CanaryEnvelopeRefusal::DISTANCE_BELOW_MIN_TICKS;
    }
    const std::uint64_t distance = p.best_bid_paise - p.limit_paise;
    const std::uint64_t ticks = distance / p.tick_paise;
    if (ticks < canary_min_distance_ticks) {
        return CanaryEnvelopeRefusal::DISTANCE_BELOW_MIN_TICKS;
    }
    if (distance < canary_min_distance_paise) {
        return CanaryEnvelopeRefusal::DISTANCE_BELOW_MIN_PAISE;
    }
    // At most 9,999,999 x 100,000: no overflow.
    const std::uint64_t premium = p.limit_paise * p.lot_size;
    if (premium > canary_premium_cap_paise) {
        return CanaryEnvelopeRefusal::PREMIUM_ABOVE_CAP;
    }
    return CanaryEnvelope{premium, ticks, distance};
}

// ---------------------------------------------------------------------------
// Names
// ---------------------------------------------------------------------------

std::string_view to_string(CanaryEnvelopeRefusal v) noexcept
{
    switch (v) {
    case CanaryEnvelopeRefusal::LOT_SIZE_INVALID:
        return "LOT_SIZE_INVALID";
    case CanaryEnvelopeRefusal::TICK_INVALID:
        return "TICK_INVALID";
    case CanaryEnvelopeRefusal::PRICE_INVALID:
        return "PRICE_INVALID";
    case CanaryEnvelopeRefusal::LIMIT_NOT_ON_TICK:
        return "LIMIT_NOT_ON_TICK";
    case CanaryEnvelopeRefusal::DISTANCE_BELOW_MIN_TICKS:
        return "DISTANCE_BELOW_MIN_TICKS";
    case CanaryEnvelopeRefusal::DISTANCE_BELOW_MIN_PAISE:
        return "DISTANCE_BELOW_MIN_PAISE";
    case CanaryEnvelopeRefusal::PREMIUM_ABOVE_CAP:
        return "PREMIUM_ABOVE_CAP";
    case CanaryEnvelopeRefusal::INSTRUMENT_INVALID:
        return "INSTRUMENT_INVALID";
    }
    return "INVALID";
}

std::string_view to_string(CanaryTripCause v) noexcept
{
    switch (v) {
    case CanaryTripCause::PLACEMENT_UNCERTAIN:
        return "PLACEMENT_UNCERTAIN";
    case CanaryTripCause::OPEN_NOT_CONFIRMED:
        return "OPEN_NOT_CONFIRMED";
    case CanaryTripCause::FILL_DETECTED:
        return "FILL_DETECTED";
    case CanaryTripCause::CANCEL_FAILED:
        return "CANCEL_FAILED";
    case CanaryTripCause::CANCEL_NOT_CONFIRMED:
        return "CANCEL_NOT_CONFIRMED";
    case CanaryTripCause::ORDER_AMBIGUOUS:
        return "ORDER_AMBIGUOUS";
    case CanaryTripCause::UNEXPECTED_STATE:
        return "UNEXPECTED_STATE";
    }
    return "INVALID";
}

std::string_view to_string(CanaryOrderState v) noexcept
{
    switch (v) {
    case CanaryOrderState::ABSENT:
        return "ABSENT";
    case CanaryOrderState::PENDING:
        return "PENDING";
    case CanaryOrderState::OPEN:
        return "OPEN";
    case CanaryOrderState::CANCELLED:
        return "CANCELLED";
    case CanaryOrderState::REJECTED:
        return "REJECTED";
    case CanaryOrderState::FILLED:
        return "FILLED";
    case CanaryOrderState::AMBIGUOUS:
        return "AMBIGUOUS";
    }
    return "INVALID";
}

std::string_view to_string(CanaryStep v) noexcept
{
    switch (v) {
    case CanaryStep::SESSION:
        return "SESSION";
    case CanaryStep::PLACE:
        return "PLACE";
    case CanaryStep::CONFIRM_OPEN:
        return "CONFIRM_OPEN";
    case CanaryStep::CANCEL:
        return "CANCEL";
    case CanaryStep::CONFIRM_CANCELLED:
        return "CONFIRM_CANCELLED";
    }
    return "INVALID";
}

std::string_view to_string(CanaryError v) noexcept
{
    switch (v) {
    case CanaryError::REQUEST_COMPOSITION_FAILED:
        return "REQUEST_COMPOSITION_FAILED";
    case CanaryError::TRANSPORT_NOT_SENT:
        return "TRANSPORT_NOT_SENT";
    case CanaryError::TRANSPORT_OUTCOME_UNKNOWN:
        return "TRANSPORT_OUTCOME_UNKNOWN";
    case CanaryError::HTTP_STATUS_UNEXPECTED:
        return "HTTP_STATUS_UNEXPECTED";
    case CanaryError::BODY_MALFORMED:
        return "BODY_MALFORMED";
    case CanaryError::BODY_TOO_DEEP:
        return "BODY_TOO_DEEP";
    case CanaryError::BODY_TOO_LARGE:
        return "BODY_TOO_LARGE";
    case CanaryError::FIELD_MISSING:
        return "FIELD_MISSING";
    case CanaryError::FIELD_TYPE_MISMATCH:
        return "FIELD_TYPE_MISMATCH";
    case CanaryError::FIELD_VALUE_INVALID:
        return "FIELD_VALUE_INVALID";
    case CanaryError::PREREQUISITE_FAILED:
        return "PREREQUISITE_FAILED";
    case CanaryError::LATCH_TRIPPED:
        return "LATCH_TRIPPED";
    case CanaryError::STATE_TIMEOUT:
        return "STATE_TIMEOUT";
    case CanaryError::ORDER_REJECTED:
        return "ORDER_REJECTED";
    case CanaryError::ORDER_FILLED:
        return "ORDER_FILLED";
    case CanaryError::ORDER_AMBIGUOUS:
        return "ORDER_AMBIGUOUS";
    case CanaryError::UNEXPECTED_STATE:
        return "UNEXPECTED_STATE";
    case CanaryError::ORDER_ID_UNKNOWN:
        return "ORDER_ID_UNKNOWN";
    case CanaryError::OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    }
    return "INVALID";
}

std::string_view to_string(CanaryOutcome v) noexcept
{
    switch (v) {
    case CanaryOutcome::PASS:
        return "PASS";
    case CanaryOutcome::FAIL:
        return "FAIL";
    case CanaryOutcome::MANUAL_ACTION_REQUIRED:
        return "MANUAL_ACTION_REQUIRED";
    }
    return "INVALID";
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

std::optional<CanaryOrderParameters> CanaryOptions::order() const noexcept
{
    if (!instrument_id || !lot_size || !tick_paise || !best_bid_paise || !limit_paise) {
        return std::nullopt;
    }
    return CanaryOrderParameters{*instrument_id, *lot_size, *tick_paise, *best_bid_paise,
                                 *limit_paise};
}

std::variant<CanaryOptions, DrillArgFailure>
parse_canary_arguments(std::span<const std::string_view> args) noexcept
{
    try {
        CanaryOptions o;
        std::set<std::string, std::less<>> seen;
        const std::size_t none = args.size();
        for (std::size_t i = 0; i < args.size(); ++i) {
            const std::string_view arg = args[i];
            const auto refuse = [i](DrillArgError kind, std::string_view flag) {
                return DrillArgFailure{kind, i, flag};
            };

            if (arg == flag_execute_canary) {
                if (o.execute) {
                    return refuse(DrillArgError::DUPLICATE, flag_execute_canary);
                }
                o.execute = true;
                continue;
            }
            if (!arg.starts_with("--")) {
                return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});
            }
            const std::size_t eq = arg.find('=');
            const std::string_view name = arg.substr(0, eq);
            if (name == flag_execute_canary) {
                return refuse(DrillArgError::MALFORMED, flag_execute_canary);
            }

            if (name.starts_with("--LT_")) {
                const std::string_view key = name.substr(2);
                if (eq == std::string_view::npos || !is_protocol_identifier(key)) {
                    return refuse(DrillArgError::MALFORMED, {});
                }
                if (key == key_rest_base_uri) {
                    return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});  // Use the named flag.
                }
                if (!seen.emplace(key).second) {
                    return refuse(DrillArgError::DUPLICATE, {});
                }
                o.config.set(std::string{key}, std::string{arg.substr(eq + 1)});
                continue;
            }

            constexpr std::string_view flags[] = {
                flag_auth_id,    flag_rest_base_uri, flag_session_path,  flag_orders_path,
                flag_place_path, flag_cancel_path,   flag_instrument_id, flag_lot_size,
                flag_tick_size,  flag_best_bid,      flag_limit_price};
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
            const auto bad = [&] { return refuse(DrillArgError::INVALID_VALUE, flag); };

            if (flag == flag_auth_id) {
                if (!is_valid_auth_id(value)) {
                    return bad();
                }
                o.auth_id = std::string{value};
            } else if (flag == flag_rest_base_uri) {
                // The base must not carry a query: the paths are appended to it.
                if (!std::holds_alternative<Endpoint>(parse_endpoint(value, Scheme::HTTPS)) ||
                    value.find('?') != std::string_view::npos) {
                    return bad();
                }
                o.rest_base_uri = std::string{value};
                o.config.set(std::string{key_rest_base_uri}, std::string{value});
            } else if (flag == flag_session_path || flag == flag_orders_path ||
                       flag == flag_place_path || flag == flag_cancel_path) {
                if (!is_valid_drill_path(value)) {
                    return bad();
                }
                std::optional<std::string>& slot = flag == flag_session_path  ? o.session_path
                                                   : flag == flag_orders_path ? o.orders_path
                                                   : flag == flag_place_path  ? o.place_path
                                                                              : o.cancel_path;
                slot = std::string{value};
            } else if (flag == flag_instrument_id || flag == flag_lot_size) {
                const std::optional<std::uint64_t> n = parse_digits(value, 10);
                if (!n || *n == 0) {
                    return bad();
                }
                (flag == flag_instrument_id ? o.instrument_id : o.lot_size) = *n;
            } else {
                const std::optional<std::uint64_t> paise = parse_price_paise(value);
                if (!paise) {
                    return bad();
                }
                (flag == flag_tick_size  ? o.tick_paise
                 : flag == flag_best_bid ? o.best_bid_paise
                                         : o.limit_paise) = *paise;
            }
        }

        const std::pair<bool, std::string_view> required[] = {
            {o.rest_base_uri.has_value(), flag_rest_base_uri},
            {o.session_path.has_value(), flag_session_path},
            {o.orders_path.has_value(), flag_orders_path},
            {o.place_path.has_value(), flag_place_path},
            {o.cancel_path.has_value(), flag_cancel_path},
            {o.instrument_id.has_value(), flag_instrument_id},
            {o.lot_size.has_value(), flag_lot_size},
            {o.tick_paise.has_value(), flag_tick_size},
            {o.best_bid_paise.has_value(), flag_best_bid},
            {o.limit_paise.has_value(), flag_limit_price},
        };
        for (const auto& [given, flag] : required) {
            if (!given) {
                return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag};
            }
        }
        return o;
    } catch (...) {
        return DrillArgFailure{DrillArgError::OUT_OF_MEMORY, args.size(), {}};
    }
}

std::optional<DrillGuardRefusal> check_canary_guard(const CanaryOptions& options) noexcept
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
// Vocabulary, tag, latch
// ---------------------------------------------------------------------------

std::variant<CanaryVocabulary, ConfigError>
load_canary_vocabulary(const ConfigSource& source) noexcept
{
    try {
        return load_vocabulary(source);
    } catch (...) {
        return ConfigError{ConfigErrorKind::OUT_OF_MEMORY, {}};
    }
}

std::optional<std::string> make_canary_tag(std::string_view prefix, std::uint64_t seed)
{
    if (!is_protocol_identifier(prefix) || prefix.size() > max_canary_tag_prefix) {
        return std::nullopt;
    }
    std::string tag{prefix};
    tag.append(std::to_string(seed % tag_suffix_modulus));
    if (tag.size() > max_canary_tag_size) {
        return std::nullopt;
    }
    return tag;
}

bool CanaryLatch::claim_placement() noexcept
{
    if (claimed_ || cause_) {
        return false;
    }
    claimed_ = true;
    return true;
}

void CanaryLatch::trip(CanaryTripCause cause) noexcept
{
    if (!cause_) {
        cause_ = cause;
    }
}

// ---------------------------------------------------------------------------
// Order book and placement response
// ---------------------------------------------------------------------------

std::variant<CanaryBookEntry, JsonPathError>
read_canary_book(std::string_view body, std::span<const std::string> array_path,
                 const CanaryVocabulary& vocabulary, std::string_view tag) noexcept
{
    try {
        auto parsed = JsonDomParser{body}.run();
        if (const auto* e = std::get_if<JsonPathError>(&parsed)) {
            return *e;
        }
        const JsonNode* array = at_path(std::get<JsonNode>(parsed), array_path);
        if (array == nullptr) {
            return JsonPathError::NOT_FOUND;
        }
        if (array->kind != JsonNode::Kind::ARRAY) {
            return JsonPathError::WRONG_TYPE;
        }
        const JsonNode* match = nullptr;
        std::size_t matches = 0;
        for (const JsonNode& entry : array->children) {
            if (entry.kind != JsonNode::Kind::OBJECT) {
                continue;
            }
            const JsonNode* t = entry.member(vocabulary.book_tag_field);
            if (t != nullptr && t->kind == JsonNode::Kind::STRING && t->text == tag) {
                match = &entry;
                ++matches;
            }
        }
        CanaryBookEntry out;
        if (matches == 0) {
            return out;  // ABSENT
        }
        if (matches > 1) {
            out.state = CanaryOrderState::AMBIGUOUS;
            return out;
        }
        const JsonNode* status = match->member(vocabulary.book_status_field);
        const JsonNode* filled = match->member(vocabulary.book_filled_field);
        if (status == nullptr || filled == nullptr) {
            return JsonPathError::NOT_FOUND;
        }
        if (status->kind != JsonNode::Kind::STRING) {
            return JsonPathError::WRONG_TYPE;
        }
        const auto quantity = quantity_of(*filled);
        if (const auto* e = std::get_if<JsonPathError>(&quantity)) {
            return *e;
        }
        out.filled = std::get<std::uint64_t>(quantity);
        if (listed(vocabulary.status_open, status->text)) {
            out.state = CanaryOrderState::OPEN;
        } else if (listed(vocabulary.status_cancelled, status->text)) {
            out.state = CanaryOrderState::CANCELLED;
        } else if (listed(vocabulary.status_rejected, status->text)) {
            out.state = CanaryOrderState::REJECTED;
        } else if (listed(vocabulary.status_filled, status->text)) {
            out.state = CanaryOrderState::FILLED;
        } else {
            out.state = CanaryOrderState::PENDING;
        }
        if (const JsonNode* id = match->member(vocabulary.book_order_id_field)) {
            auto order_id = order_id_of(*id);
            if (const auto* e = std::get_if<JsonPathError>(&order_id)) {
                return *e;
            }
            out.order_id = std::get<CanaryOrderId>(std::move(order_id));
        }
        return out;
    } catch (...) {
        return JsonPathError::OUT_OF_MEMORY;
    }
}

std::variant<CanaryOrderId, JsonPathError>
read_canary_order_id(std::string_view body, const CanaryVocabulary& vocabulary) noexcept
{
    try {
        auto parsed = JsonDomParser{body}.run();
        if (const auto* e = std::get_if<JsonPathError>(&parsed)) {
            return *e;
        }
        const JsonNode* node = at_path(std::get<JsonNode>(parsed), vocabulary.order_id_path);
        if (node == nullptr) {
            return JsonPathError::NOT_FOUND;
        }
        return order_id_of(*node);
    } catch (...) {
        return JsonPathError::OUT_OF_MEMORY;
    }
}

namespace {

std::optional<std::string> scalar_text(const JsonNode* node)
{
    if (node == nullptr ||
        (node->kind != JsonNode::Kind::NUMBER && node->kind != JsonNode::Kind::STRING)) {
        return std::nullopt;
    }
    return node->text;
}

}  // namespace

std::variant<std::vector<std::vector<std::optional<std::string>>>, JsonPathError>
read_json_object_rows(std::string_view body, std::span<const std::string> array_path,
                      std::span<const std::string> fields) noexcept
{
    try {
        auto parsed = JsonDomParser{body}.run();
        if (const auto* e = std::get_if<JsonPathError>(&parsed)) {
            return *e;
        }
        const JsonNode* array = at_path(std::get<JsonNode>(parsed), array_path);
        if (array == nullptr) {
            return JsonPathError::NOT_FOUND;
        }
        if (array->kind != JsonNode::Kind::ARRAY) {
            return JsonPathError::WRONG_TYPE;
        }
        std::vector<std::vector<std::optional<std::string>>> rows;
        rows.reserve(array->children.size());
        for (const JsonNode& entry : array->children) {
            if (entry.kind != JsonNode::Kind::OBJECT) {
                continue;
            }
            std::vector<std::optional<std::string>>& row = rows.emplace_back();
            row.reserve(fields.size());
            for (const std::string& field : fields) {
                row.push_back(scalar_text(entry.member(field)));
            }
        }
        return rows;
    } catch (...) {
        return JsonPathError::OUT_OF_MEMORY;
    }
}

std::variant<std::string, JsonPathError> read_json_scalar(std::string_view body,
                                                          std::span<const std::string> path) noexcept
{
    try {
        auto parsed = JsonDomParser{body}.run();
        if (const auto* e = std::get_if<JsonPathError>(&parsed)) {
            return *e;
        }
        const JsonNode* node = at_path(std::get<JsonNode>(parsed), path);
        if (node == nullptr) {
            return JsonPathError::NOT_FOUND;
        }
        std::optional<std::string> text = scalar_text(node);
        if (!text) {
            return JsonPathError::WRONG_TYPE;
        }
        return std::move(*text);
    } catch (...) {
        return JsonPathError::OUT_OF_MEMORY;
    }
}

// ---------------------------------------------------------------------------
// Report
// ---------------------------------------------------------------------------

std::string CanaryStepReport::render() const
{
    std::string line = "canary";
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
        append_field(line, polls ? "window_ms" : "latency_ms",
                     static_cast<std::uint64_t>(std::max<long long>(0, latency->count())));
    }
    if (polls) {
        append_field(line, "polls", static_cast<std::uint64_t>(*polls));
    }
    if (observed) {
        append_field(line, "observed", to_string(*observed));
    }
    if (filled) {
        append_field(line, "filled_qty", *filled);
    }
    return line;
}

std::string CanaryReport::render_summary() const
{
    std::uint64_t failed = 0;
    std::uint64_t skipped = 0;
    for (const CanaryStepReport& s : steps) {
        failed += s.result == DrillStepResult::FAIL ? 1U : 0U;
        skipped += s.result == DrillStepResult::SKIPPED ? 1U : 0U;
    }
    std::string line = "canary";
    append_field(line, "summary", to_string(outcome));
    append_field(line, "steps", static_cast<std::uint64_t>(steps.size()));
    append_field(line, "failed", failed);
    append_field(line, "skipped", skipped);
    append_field(line, "latch", trip ? "TRIPPED" : "ARMED");
    if (trip) {
        append_field(line, "trip", to_string(*trip));
    }
    return line;
}

// ---------------------------------------------------------------------------
// Drill
// ---------------------------------------------------------------------------

std::optional<std::string> CanaryDrill::compose_place_body(const CanaryPlan& plan) noexcept
{
    try {
        const CanaryVocabulary& v = plan.vocabulary;
        std::string b;
        b.push_back('{');
        append_member_name(b, v.instrument_field);
        b.append(std::to_string(plan.order.instrument_id));
        b.push_back(',');
        append_member_name(b, v.side_field);
        append_quoted(b, v.side_buy_value);
        b.push_back(',');
        // Exactly one lot: the quantity is the lot size and nothing else.
        append_member_name(b, v.quantity_field);
        b.append(std::to_string(plan.order.lot_size));
        b.push_back(',');
        append_member_name(b, v.limit_price_field);
        b.append(format_paise(plan.order.limit_paise));
        b.push_back(',');
        append_member_name(b, v.tag_field);
        append_quoted(b, plan.tag);
        for (const auto& [name, value] : v.static_strings) {
            b.push_back(',');
            append_member_name(b, name);
            append_quoted(b, value);
        }
        for (const auto& [name, value] : v.static_numbers) {
            b.push_back(',');
            append_member_name(b, name);
            b.append(value);
        }
        b.push_back('}');
        return b;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<std::pair<std::string, std::string>>
CanaryDrill::compose_cancel(const CanaryPlan& plan, const CanaryOrderId& order_id) noexcept
{
    try {
        const CanaryVocabulary& v = plan.vocabulary;
        std::string target = plan.cancel_target;
        std::string body;
        if (v.cancel_method == HttpMethod::DELETE_) {
            // Order ids and tags are [A-Za-z0-9_-]: nothing to percent-encode.
            target.push_back('?');
            target.append(v.cancel_order_id_param);
            target.push_back('=');
            target.append(order_id.text);
            if (v.cancel_tag_param) {
                target.push_back('&');
                target.append(*v.cancel_tag_param);
                target.push_back('=');
                target.append(plan.tag);
            }
            for (const auto& [name, value] : v.cancel_static_params) {
                target.push_back('&');
                target.append(name);
                target.push_back('=');
                target.append(value);
            }
        } else {
            body.push_back('{');
            append_member_name(body, v.cancel_order_id_param);
            if (order_id.numeric) {
                body.append(order_id.text);
            } else {
                append_quoted(body, order_id.text);
            }
            if (v.cancel_tag_param) {
                body.push_back(',');
                append_member_name(body, *v.cancel_tag_param);
                append_quoted(body, plan.tag);
            }
            body.push_back('}');
        }
        return std::pair<std::string, std::string>{std::move(target), std::move(body)};
    } catch (...) {
        return std::nullopt;
    }
}

void CanaryDrill::add_token_header(HttpRequest& request, const DrillRestVocabulary& vocabulary,
                                   const Credential& token)
{
    HttpHeader& header = request.headers.emplace_back();
    header.name = vocabulary.auth_header;
    const std::string_view value = CredentialAccess::view(token);
    header.value.reserve(value.size());
    header.value.append(value);
}

namespace {

struct PollResult {
    std::optional<CanaryBookEntry> entry;  // The last entry read.
    std::optional<CanaryError> last_error;
    std::optional<std::uint16_t> last_status;
    std::uint32_t polls{0};
    milliseconds window{0};
    bool timed_out{false};
};

bool settled_for_open(const CanaryBookEntry& e) noexcept
{
    return e.filled > 0 ||
           (e.state != CanaryOrderState::ABSENT && e.state != CanaryOrderState::PENDING);
}

bool settled_for_cancel(const CanaryBookEntry& e) noexcept
{
    return e.filled > 0 ||
           (e.state != CanaryOrderState::ABSENT && e.state != CanaryOrderState::PENDING &&
            e.state != CanaryOrderState::OPEN);
}

// Queries the book until `settled` holds for the tagged entry or the state
// timeout passes. A failed query is counted and polling goes on.
template <typename Send>
PollResult poll_book(const CanaryPlan& plan, Send& send, DrillClock& clock,
                     bool (*settled)(const CanaryBookEntry&) noexcept)
{
    PollResult r;
    const auto start = clock.now();
    const auto deadline = start + plan.vocabulary.state_timeout;
    for (;;) {
        ++r.polls;
        HttpRequest request{
            std::string{canary_operation_book}, HttpMethod::GET, plan.orders_target, {}, {}};
        HttpResult result = send(request);
        if (!result.has_response()) {
            r.last_error = to_canary_error(result.failure());
        } else {
            r.last_status = result.response().status;
            if (result.response().status != http_ok) {
                r.last_error = CanaryError::HTTP_STATUS_UNEXPECTED;
            } else {
                auto read = read_canary_book(result.response().body,
                                             plan.session_vocabulary.orders_array_path,
                                             plan.vocabulary, plan.tag);
                if (const auto* e = std::get_if<JsonPathError>(&read)) {
                    r.last_error = to_canary_error(*e);
                } else {
                    r.last_error.reset();
                    r.entry = std::get<CanaryBookEntry>(std::move(read));
                }
            }
        }
        wipe_response(result);
        if (!r.last_error && r.entry && settled(*r.entry)) {
            break;
        }
        const auto now = clock.now();
        if (now >= deadline) {
            r.timed_out = true;
            break;
        }
        const milliseconds remaining = std::chrono::duration_cast<milliseconds>(deadline - now);
        clock.sleep_for(std::clamp(remaining, milliseconds{1}, plan.vocabulary.poll_interval));
    }
    r.window = elapsed_ms(start, clock.now());
    return r;
}

CanaryStepReport poll_report(CanaryStep step, const PollResult& r)
{
    CanaryStepReport report{step, DrillStepResult::FAIL, {}, r.last_status, r.window, r.polls, {},
                            {}};
    if (r.entry) {
        report.observed = r.entry->state;
        report.filled = r.entry->filled;
    }
    return report;
}

CanaryStepReport skipped(CanaryStep step)
{
    return CanaryStepReport{
        step, DrillStepResult::SKIPPED, CanaryError::PREREQUISITE_FAILED, {}, {}, {}, {}, {}};
}

}  // namespace

CanaryReport CanaryDrill::run(const CanaryPlan& plan, HttpTransportPort& rest,
                              const DrillRestCredentials& credentials, DrillClock& clock,
                              CanaryLatch& latch) noexcept
{
    CanaryReport report;
    try {
        report.steps.reserve(5);
    } catch (...) {
        return report;  // Nothing ran; the outcome is FAIL.
    }
    const auto finish = [&](CanaryOutcome outcome) -> CanaryReport {
        report.outcome = outcome;
        report.trip = latch.cause();
        return std::move(report);
    };
    const auto skip_from = [&](CanaryStep first) {
        for (auto s = static_cast<std::uint8_t>(first);
             s <= static_cast<std::uint8_t>(CanaryStep::CONFIRM_CANCELLED); ++s) {
            report.steps.push_back(skipped(static_cast<CanaryStep>(s)));
        }
    };

    try {
        // The envelope again, so that no caller can place outside it.
        if (!std::holds_alternative<CanaryEnvelope>(check_canary_envelope(plan.order)) ||
            plan.tag.empty() || plan.tag.size() > max_canary_tag_size) {
            skip_from(CanaryStep::SESSION);
            return finish(CanaryOutcome::FAIL);
        }

        // 1. SESSION
        std::optional<Credential> token;
        {
            CanaryStepReport step{
                CanaryStep::SESSION, DrillStepResult::FAIL, {}, {}, {}, {}, {}, {}};
            HttpRequest request{std::string{canary_operation_session},
                                HttpMethod::POST,
                                plan.session_target,
                                {},
                                {}};
            std::optional<SecretString> body =
                HandshakeDrill::compose_session_body(plan.session_vocabulary, credentials);
            if (!body) {
                step.error = CanaryError::REQUEST_COMPOSITION_FAILED;
            } else {
                request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
                request.body.reserve(body->view().size());
                request.body.append(body->view());
                const auto start = clock.now();
                HttpResult result = rest.send(request);
                step.latency = elapsed_ms(start, clock.now());
                secure_wipe(request.body);
                if (!result.has_response()) {
                    step.error = to_canary_error(result.failure());
                } else {
                    step.http_status = result.response().status;
                    if (result.response().status != http_ok) {
                        step.error = CanaryError::HTTP_STATUS_UNEXPECTED;
                    } else {
                        auto taken = json_take_credential(result.response().body,
                                                          plan.session_vocabulary.token_path);
                        if (const auto* e = std::get_if<JsonPathError>(&taken)) {
                            step.error = to_canary_error(*e);
                        } else {
                            token.emplace(std::get<Credential>(std::move(taken)));
                            step.result = DrillStepResult::PASS;
                        }
                    }
                }
                wipe_response(result);
            }
            report.steps.push_back(step);
            if (!token) {
                skip_from(CanaryStep::PLACE);
                return finish(CanaryOutcome::FAIL);
            }
        }

        // Every later request carries the token; the header is wiped after
        // each send.
        const auto send = [&](HttpRequest& request) -> HttpResult {
            try {
                add_token_header(request, plan.session_vocabulary, *token);
            } catch (...) {
                for (HttpHeader& header : request.headers) {
                    secure_wipe(header.value);
                }
                return TransportFailure::NOT_SENT;
            }
            HttpResult result = rest.send(request);
            for (HttpHeader& header : request.headers) {
                secure_wipe(header.value);
            }
            return result;
        };

        // 2. PLACE
        std::optional<CanaryOrderId> order_id;
        bool place_refused = false;  // A 4xx answer: the venue refused the request.
        {
            CanaryStepReport step{CanaryStep::PLACE, DrillStepResult::FAIL, {}, {}, {}, {}, {}, {}};
            std::optional<std::string> body = compose_place_body(plan);
            if (!body) {
                step.error = CanaryError::REQUEST_COMPOSITION_FAILED;
                report.steps.push_back(step);
                skip_from(CanaryStep::CONFIRM_OPEN);
                return finish(CanaryOutcome::FAIL);
            }
            if (!latch.claim_placement()) {
                step.error = CanaryError::LATCH_TRIPPED;
                report.steps.push_back(step);
                skip_from(CanaryStep::CONFIRM_OPEN);
                return finish(CanaryOutcome::FAIL);
            }
            HttpRequest request{std::string{canary_operation_place},
                                HttpMethod::POST,
                                plan.place_target,
                                {HttpHeader{"Content-Type", "application/json"}},
                                std::move(*body)};
            const auto start = clock.now();
            HttpResult result = send(request);
            step.latency = elapsed_ms(start, clock.now());
            if (!result.has_response()) {
                step.error = to_canary_error(result.failure());
                if (result.failure() == TransportFailure::NOT_SENT) {
                    // Certainly never left the process: nothing was placed.
                    report.steps.push_back(step);
                    skip_from(CanaryStep::CONFIRM_OPEN);
                    return finish(CanaryOutcome::FAIL);
                }
                latch.trip(CanaryTripCause::PLACEMENT_UNCERTAIN);
            } else {
                const std::uint16_t status = result.response().status;
                step.http_status = status;
                if (status == http_ok) {
                    auto id = read_canary_order_id(result.response().body, plan.vocabulary);
                    if (const auto* e = std::get_if<JsonPathError>(&id)) {
                        step.error = to_canary_error(*e);
                        latch.trip(CanaryTripCause::PLACEMENT_UNCERTAIN);
                    } else {
                        order_id = std::get<CanaryOrderId>(std::move(id));
                        step.result = DrillStepResult::PASS;
                    }
                } else {
                    step.error = CanaryError::HTTP_STATUS_UNEXPECTED;
                    if (status >= 400 && status < 500) {
                        place_refused = true;
                    } else {
                        latch.trip(CanaryTripCause::PLACEMENT_UNCERTAIN);
                    }
                }
            }
            wipe_response(result);
            report.steps.push_back(step);
        }

        // From here on an order may exist: the book is read even when the
        // placement failed, so that a placed order is found and cancelled.

        // 3. CONFIRM_OPEN
        bool cancel_needed = false;
        bool manual = false;
        {
            const PollResult polled = poll_book(plan, send, clock, &settled_for_open);
            CanaryStepReport step = poll_report(CanaryStep::CONFIRM_OPEN, polled);
            const std::optional<CanaryBookEntry>& entry = polled.entry;
            if (entry && entry->order_id) {
                if (!order_id) {
                    order_id = entry->order_id;
                } else if (order_id->text != entry->order_id->text) {
                    step.error = CanaryError::ORDER_AMBIGUOUS;
                    latch.trip(CanaryTripCause::ORDER_AMBIGUOUS);
                    report.steps.push_back(step);
                    skip_from(CanaryStep::CANCEL);
                    return finish(CanaryOutcome::MANUAL_ACTION_REQUIRED);
                }
            }
            const CanaryOrderState state = entry ? entry->state : CanaryOrderState::ABSENT;
            const std::uint64_t filled = entry ? entry->filled : 0;
            if (polled.timed_out) {
                step.error = CanaryError::STATE_TIMEOUT;
            }
            if (filled > 0) {
                step.error = CanaryError::ORDER_FILLED;
                latch.trip(CanaryTripCause::FILL_DETECTED);
                manual = true;
                cancel_needed = state != CanaryOrderState::FILLED &&
                                state != CanaryOrderState::CANCELLED &&
                                state != CanaryOrderState::REJECTED;
            } else if (polled.timed_out) {
                if (state == CanaryOrderState::ABSENT && place_refused) {
                    // The venue refused the request and the book never showed
                    // the order: nothing is working.
                    report.steps.push_back(step);
                    skip_from(CanaryStep::CANCEL);
                    return finish(CanaryOutcome::FAIL);
                }
                latch.trip(CanaryTripCause::OPEN_NOT_CONFIRMED);
                cancel_needed = true;  // The order may be pending or working.
            } else if (state == CanaryOrderState::OPEN) {
                step.result = place_refused ? DrillStepResult::FAIL : DrillStepResult::PASS;
                if (place_refused) {
                    step.error = CanaryError::UNEXPECTED_STATE;
                    latch.trip(CanaryTripCause::UNEXPECTED_STATE);
                }
                cancel_needed = true;
            } else if (state == CanaryOrderState::REJECTED) {
                step.error = CanaryError::ORDER_REJECTED;
                report.steps.push_back(step);
                skip_from(CanaryStep::CANCEL);
                return finish(CanaryOutcome::FAIL);
            } else if (state == CanaryOrderState::CANCELLED) {
                step.error = CanaryError::UNEXPECTED_STATE;
                latch.trip(CanaryTripCause::UNEXPECTED_STATE);
                report.steps.push_back(step);
                skip_from(CanaryStep::CANCEL);
                return finish(CanaryOutcome::FAIL);
            } else if (state == CanaryOrderState::FILLED) {
                step.error = CanaryError::ORDER_FILLED;
                latch.trip(CanaryTripCause::FILL_DETECTED);
                manual = true;
            } else {  // AMBIGUOUS
                step.error = CanaryError::ORDER_AMBIGUOUS;
                latch.trip(CanaryTripCause::ORDER_AMBIGUOUS);
                manual = true;
            }
            report.steps.push_back(step);
        }

        if (!cancel_needed) {
            skip_from(CanaryStep::CANCEL);
            return finish(CanaryOutcome::MANUAL_ACTION_REQUIRED);
        }

        // 4. CANCEL
        {
            CanaryStepReport step{
                CanaryStep::CANCEL, DrillStepResult::FAIL, {}, {}, {}, {}, {}, {}};
            if (!order_id) {
                step.error = CanaryError::ORDER_ID_UNKNOWN;
                latch.trip(CanaryTripCause::CANCEL_FAILED);
                report.steps.push_back(step);
                skip_from(CanaryStep::CONFIRM_CANCELLED);
                return finish(CanaryOutcome::MANUAL_ACTION_REQUIRED);
            }
            std::optional<std::pair<std::string, std::string>> cancel =
                compose_cancel(plan, *order_id);
            if (!cancel) {
                step.error = CanaryError::REQUEST_COMPOSITION_FAILED;
                latch.trip(CanaryTripCause::CANCEL_FAILED);
            } else {
                HttpRequest request{std::string{canary_operation_cancel},
                                    plan.vocabulary.cancel_method,
                                    std::move(cancel->first),
                                    {},
                                    std::move(cancel->second)};
                if (!request.body.empty()) {
                    request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
                }
                const auto start = clock.now();
                HttpResult result = send(request);
                step.latency = elapsed_ms(start, clock.now());
                if (!result.has_response()) {
                    step.error = to_canary_error(result.failure());
                    latch.trip(CanaryTripCause::CANCEL_FAILED);
                } else {
                    step.http_status = result.response().status;
                    if (result.response().status == http_ok) {
                        step.result = DrillStepResult::PASS;
                    } else {
                        step.error = CanaryError::HTTP_STATUS_UNEXPECTED;
                        latch.trip(CanaryTripCause::CANCEL_FAILED);
                    }
                }
                wipe_response(result);
            }
            report.steps.push_back(step);
        }

        // 5. CONFIRM_CANCELLED: read the book whatever the cancel's answer was.
        {
            const PollResult polled = poll_book(plan, send, clock, &settled_for_cancel);
            CanaryStepReport step = poll_report(CanaryStep::CONFIRM_CANCELLED, polled);
            const CanaryOrderState state =
                polled.entry ? polled.entry->state : CanaryOrderState::ABSENT;
            const std::uint64_t filled = polled.entry ? polled.entry->filled : 0;
            bool safe = false;
            if (filled > 0) {
                step.error = CanaryError::ORDER_FILLED;
                latch.trip(CanaryTripCause::FILL_DETECTED);
            } else if (polled.timed_out) {
                step.error = CanaryError::STATE_TIMEOUT;
                latch.trip(CanaryTripCause::CANCEL_NOT_CONFIRMED);
            } else if (state == CanaryOrderState::CANCELLED) {
                step.result = DrillStepResult::PASS;
                safe = true;
            } else if (state == CanaryOrderState::REJECTED) {
                step.error = CanaryError::UNEXPECTED_STATE;
                latch.trip(CanaryTripCause::UNEXPECTED_STATE);
                safe = true;  // A rejected order is not working.
            } else if (state == CanaryOrderState::FILLED) {
                step.error = CanaryError::ORDER_FILLED;
                latch.trip(CanaryTripCause::FILL_DETECTED);
            } else {  // AMBIGUOUS
                step.error = CanaryError::ORDER_AMBIGUOUS;
                latch.trip(CanaryTripCause::ORDER_AMBIGUOUS);
            }
            report.steps.push_back(step);
            if (!safe || manual) {
                return finish(CanaryOutcome::MANUAL_ACTION_REQUIRED);
            }
        }

        bool all_passed = !latch.tripped();
        for (const CanaryStepReport& s : report.steps) {
            all_passed = all_passed && s.result == DrillStepResult::PASS;
        }
        return finish(all_passed ? CanaryOutcome::PASS : CanaryOutcome::FAIL);
    } catch (...) {
        // An allocation failure part way: an order may exist.
        report.outcome =
            latch.placement_claimed() ? CanaryOutcome::MANUAL_ACTION_REQUIRED : CanaryOutcome::FAIL;
        report.trip = latch.cause();
        return report;
    }
}

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

std::string_view canary_usage() noexcept
{
    return "usage: live_canary_drill --execute-canary --auth-id=<gate id> --rest-base-uri=<https "
           "base URI>\n"
           "  --session-path=</path> --orders-path=</path> --place-path=</path> "
           "--cancel-path=</path>\n"
           "  --instrument-id=<n> --lot-size=<n> --tick-size=<rupees> --best-bid=<rupees>\n"
           "  --limit-price=<rupees> [--LT_KEY=value ...]\n"
           "One BUY of exactly one lot. Refused unless the limit is on the tick, at least 15 "
           "ticks\n"
           "and Rs 0.75 below the best bid, and limit x lot size is at most Rs 5,000.\n"
           "Credentials come only from the environment variables CANARY_REST_APP_KEY and\n"
           "CANARY_REST_SECRET_KEY; each is removed once read. Limits (LT_*), the session\n"
           "vocabulary (LT_DRILL_*), and the order vocabulary (LT_CANARY_*) come from\n"
           "--LT_KEY=value or the environment, with no defaults. Running against a real endpoint\n"
           "needs every TPLAT-044 section 9.4 precondition and the TPLAT-065 run gate.\n"
           "Exit codes: 0 PASS, 1 FAIL (no working order), 2 refused, 3 setup failed,\n"
           "4 MANUAL_ACTION_REQUIRED (cancel or check the order from the dealer terminal now).";
}

namespace {

std::string refusal(std::string_view what, std::string_view kind)
{
    std::string line = "canary refused:";
    append_field(line, what, kind);
    return line;
}

int config_failure(CanaryEnvironment& environment, const ConfigError& error)
{
    std::string line = refusal("config_error", to_string(error.kind));
    if (!error.key.empty()) {
        append_field(line, "key", error.key);
    }
    environment.err(line);
    return canary_exit_setup_failed;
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

int run_cli(std::span<const std::string_view> args, CanaryEnvironment& environment)
{
    auto parsed = parse_canary_arguments(args);
    if (const auto* failure = std::get_if<DrillArgFailure>(&parsed)) {
        std::string line = refusal("argument_error", to_string(failure->kind));
        if (failure->argument < args.size()) {
            append_field(line, "argument", static_cast<std::uint64_t>(failure->argument + 1));
        }
        if (!failure->flag.empty()) {
            append_field(line, "flag", failure->flag);
        }
        environment.err(line);
        environment.err(canary_usage());
        return canary_exit_refused;
    }
    const CanaryOptions& options = std::get<CanaryOptions>(parsed);
    if (const std::optional<DrillGuardRefusal> refused = check_canary_guard(options)) {
        environment.err(refusal("guard", to_string(*refused)));
        environment.err(canary_usage());
        return canary_exit_refused;
    }
    const CanaryOrderParameters order = *options.order();
    const auto envelope = check_canary_envelope(order);
    if (const auto* r = std::get_if<CanaryEnvelopeRefusal>(&envelope)) {
        environment.err(refusal("envelope", to_string(*r)));
        return canary_exit_refused;
    }

    // Configuration first: no credential is read and no transport is created
    // while any value is wrong.
    const LayeredConfigSource source{options.config, environment.configuration()};
    auto loaded = load_rest_config(source);
    if (const auto* e = std::get_if<ConfigError>(&loaded)) {
        return config_failure(environment, *e);
    }
    const RestConfig rest_config = std::get<RestConfig>(std::move(loaded));
    auto session_vocabulary = load_drill_rest_vocabulary(source);
    if (const auto* e = std::get_if<ConfigError>(&session_vocabulary)) {
        return config_failure(environment, *e);
    }
    auto vocabulary = load_canary_vocabulary(source);
    if (const auto* e = std::get_if<ConfigError>(&vocabulary)) {
        return config_failure(environment, *e);
    }
    CanaryPlan plan;
    const std::pair<std::string*, std::pair<const std::string*, std::string_view>> targets[] = {
        {&plan.session_target, {&*options.session_path, flag_session_path}},
        {&plan.orders_target, {&*options.orders_path, flag_orders_path}},
        {&plan.place_target, {&*options.place_path, flag_place_path}},
        {&plan.cancel_target, {&*options.cancel_path, flag_cancel_path}},
    };
    for (const auto& [out, in] : targets) {
        std::optional<std::string> target =
            compose_target(rest_config, *options.rest_base_uri, *in.first);
        if (!target) {
            return config_failure(
                environment, ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{in.second}});
        }
        *out = std::move(*target);
    }
    plan.session_vocabulary = std::get<DrillRestVocabulary>(std::move(session_vocabulary));
    plan.vocabulary = std::get<CanaryVocabulary>(std::move(vocabulary));
    plan.order = order;
    std::optional<std::string> tag =
        make_canary_tag(plan.vocabulary.tag_prefix, environment.order_tag_seed());
    if (!tag) {
        return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                       std::string{key_canary_tag_prefix}});
    }
    plan.tag = std::move(*tag);

    auto taken = environment.take_rest_credentials();
    if (const auto* f = std::get_if<DrillCredentialFailure>(&taken)) {
        std::string line = refusal("credential_error", to_string(f->kind));
        append_field(line, "variable", f->variable);
        environment.err(line);
        return canary_exit_setup_failed;
    }
    const DrillRestCredentials credentials = std::get<DrillRestCredentials>(std::move(taken));

    auto made = environment.make_rest_transport(rest_config);
    if (const auto* e = std::get_if<StartupError>(&made)) {
        std::string line = refusal("startup_error", to_string(e->kind));
        append_field(line, "transport", "REST");
        append_field(line, "os_error", static_cast<std::uint64_t>(e->os_error));
        environment.err(line);
        return canary_exit_setup_failed;
    }
    const std::unique_ptr<HttpTransportPort> rest =
        std::get<std::unique_ptr<HttpTransportPort>>(std::move(made));

    const CanaryEnvelope& checked = std::get<CanaryEnvelope>(envelope);
    std::string line = "canary";
    append_field(line, "envelope", "PASS");
    append_field(line, "premium_paise", checked.premium_paise);
    append_field(line, "distance_ticks", checked.distance_ticks);
    append_field(line, "distance_paise", checked.distance_paise);
    environment.out(line);

    CanaryLatch latch;
    const CanaryReport report =
        CanaryDrill::run(plan, *rest, credentials, environment.clock(), latch);
    // The exit code is fixed before any output, so that a failure to render a
    // line never hides the outcome.
    const int code = report.outcome == CanaryOutcome::PASS   ? canary_exit_pass
                     : report.outcome == CanaryOutcome::FAIL ? canary_exit_failed
                                                             : canary_exit_manual_action;
    try {
        for (const CanaryStepReport& step : report.steps) {
            environment.out(step.render());
        }
        environment.out(report.render_summary());
    } catch (...) {
        environment.err("canary report: error=OUT_OF_MEMORY");
    }
    if (code == canary_exit_manual_action) {
        environment.err(
            "canary MANUAL_ACTION_REQUIRED: cancel or check the order from the dealer terminal now "
            "(TPLAT-065 section 3 item 5)");
    }
    return code;
}

}  // namespace

int run_canary_cli(std::span<const std::string_view> args, CanaryEnvironment& environment) noexcept
{
    try {
        return run_cli(args, environment);
    } catch (...) {
        environment.err("canary refused: error=OUT_OF_MEMORY");
        // An exception can escape only before CanaryDrill::run() (which never
        // throws) or not at all after it: no order was placed.
        return canary_exit_setup_failed;
    }
}

}  // namespace live_transport
