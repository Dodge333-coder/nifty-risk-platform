// Offline Symphony XTS v2 REST translation layer (TPLAT-061; ADR-0004 E1-E3,
// E5). See xts_rest_translator.hpp. This file holds the strict JSON reader and
// writer and the translator. It contains no string literals: every wire name
// and value comes from the cited constants in the header, so none can be added
// here without a citation (xts_rest_translator_test checks this). No I/O, no
// clock reads except through the injected clock, no assert.

#include <trading_platform/adapters/http_transport_port.hpp>
#include <trading_platform/adapters/xts_rest_translator.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace trading_platform::adapters {

namespace {

namespace d = trading_platform::domain;
namespace w = xts_wire;

// ---------------------------------------------------------------------------
// Strict JSON reader (RFC 8259)
// ---------------------------------------------------------------------------

struct Json {
    enum class Kind : std::uint8_t { NULL_VALUE, BOOLEAN, NUMBER, STRING, ARRAY, OBJECT };

    Kind kind = Kind::NULL_VALUE;
    bool boolean = false;
    std::string text;               // NUMBER: the literal as written; STRING: decoded.
    std::vector<std::string> keys;  // OBJECT: member names, parallel to items.
    std::vector<Json> items;        // ARRAY: elements; OBJECT: member values.

    const Json* member(std::string_view name) const noexcept
    {
        for (std::size_t i = 0; i < keys.size(); ++i) {
            if (keys[i] == name) {
                return &items[i];
            }
        }
        return nullptr;
    }
};

// Well-formed UTF-8: no overlong forms, no surrogates, nothing above U+10FFFF.
bool valid_utf8(std::string_view text) noexcept
{
    std::size_t i = 0;
    while (i < text.size()) {
        const auto b0 = static_cast<unsigned char>(text[i]);
        if (b0 < 0x80u) {
            ++i;
            continue;
        }
        std::size_t extra = 0;
        unsigned char lo = 0x80u;
        unsigned char hi = 0xBFu;
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            extra = 1;
        } else if (b0 == 0xE0u) {
            extra = 2;
            lo = 0xA0u;
        } else if ((b0 >= 0xE1u && b0 <= 0xECu) || b0 == 0xEEu || b0 == 0xEFu) {
            extra = 2;
        } else if (b0 == 0xEDu) {
            extra = 2;
            hi = 0x9Fu;
        } else if (b0 == 0xF0u) {
            extra = 3;
            lo = 0x90u;
        } else if (b0 >= 0xF1u && b0 <= 0xF3u) {
            extra = 3;
        } else if (b0 == 0xF4u) {
            extra = 3;
            hi = 0x8Fu;
        } else {
            return false;
        }
        if (text.size() - i <= extra) {
            return false;
        }
        for (std::size_t k = 1; k <= extra; ++k) {
            const auto b = static_cast<unsigned char>(text[i + k]);
            const unsigned char min = k == 1 ? lo : static_cast<unsigned char>(0x80u);
            const unsigned char max = k == 1 ? hi : static_cast<unsigned char>(0xBFu);
            if (b < min || b > max) {
                return false;
            }
        }
        i += extra + 1;
    }
    return true;
}

void append_utf8(std::string& out, std::uint32_t cp)
{
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

class JsonReader {
  public:
    explicit JsonReader(std::string_view text) noexcept : text_{text} {}

    // The whole text is exactly one value, optionally surrounded by white
    // space. May throw std::bad_alloc.
    bool read(Json& out)
    {
        skip_space();
        if (!value(out, 0)) {
            return false;
        }
        skip_space();
        return pos_ == text_.size();
    }

  private:
    bool at_end() const noexcept { return pos_ >= text_.size(); }
    char peek() const noexcept { return at_end() ? '\0' : text_[pos_]; }

    void skip_space() noexcept
    {
        while (!at_end()) {
            const char c = text_[pos_];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
                return;
            }
            ++pos_;
        }
    }

    bool value(Json& out, std::size_t depth)
    {
        switch (peek()) {
        case '{':
            return object(out, depth + 1);
        case '[':
            return array(out, depth + 1);
        case '"':
            out.kind = Json::Kind::STRING;
            return string(out.text);
        case 't':
            out.kind = Json::Kind::BOOLEAN;
            out.boolean = true;
            return word('t', 'r', 'u', 'e', '\0');
        case 'f':
            out.kind = Json::Kind::BOOLEAN;
            out.boolean = false;
            return word('f', 'a', 'l', 's', 'e');
        case 'n':
            out.kind = Json::Kind::NULL_VALUE;
            return word('n', 'u', 'l', 'l', '\0');
        default:
            out.kind = Json::Kind::NUMBER;
            return number(out.text);
        }
    }

    // Matches the literal spelled by the non-NUL characters.
    bool word(char a, char b, char c, char e, char f) noexcept
    {
        for (const char ch : {a, b, c, e, f}) {
            if (ch == '\0') {
                break;
            }
            if (peek() != ch) {
                return false;
            }
            ++pos_;
        }
        return true;
    }

    bool object(Json& out, std::size_t depth)
    {
        if (depth > json_max_depth) {
            return false;
        }
        out.kind = Json::Kind::OBJECT;
        ++pos_;  // '{'
        skip_space();
        if (peek() == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            skip_space();
            if (peek() != '"') {
                return false;
            }
            std::string key;
            if (!string(key)) {
                return false;
            }
            for (const std::string& seen : out.keys) {
                if (seen == key) {
                    return false;  // Duplicate member names are ambiguous.
                }
            }
            skip_space();
            if (peek() != ':') {
                return false;
            }
            ++pos_;
            skip_space();
            Json member;
            if (!value(member, depth)) {
                return false;
            }
            out.keys.push_back(std::move(key));
            out.items.push_back(std::move(member));
            skip_space();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == '}') {
                ++pos_;
                return true;
            }
            return false;
        }
    }

    bool array(Json& out, std::size_t depth)
    {
        if (depth > json_max_depth) {
            return false;
        }
        out.kind = Json::Kind::ARRAY;
        ++pos_;  // '['
        skip_space();
        if (peek() == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            skip_space();
            Json element;
            if (!value(element, depth)) {
                return false;
            }
            out.items.push_back(std::move(element));
            skip_space();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                ++pos_;
                return true;
            }
            return false;
        }
    }

    bool hex4(std::uint32_t& out) noexcept
    {
        out = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = peek();
            std::uint32_t v = 0;
            if (c >= '0' && c <= '9') {
                v = static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                v = static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                v = static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
            out = (out << 4) | v;
            ++pos_;
        }
        return true;
    }

    bool string(std::string& out)
    {
        ++pos_;  // Opening quote.
        while (!at_end()) {
            const char c = text_[pos_++];
            if (c == '"') {
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20u) {
                return false;  // Unescaped control character.
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (at_end()) {
                return false;
            }
            const char e = text_[pos_++];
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
                if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                    return false;  // Lone low surrogate.
                }
                if (cp >= 0xD800u && cp <= 0xDBFFu) {
                    std::uint32_t low = 0;
                    if (peek() != '\\') {
                        return false;
                    }
                    ++pos_;
                    if (peek() != 'u') {
                        return false;
                    }
                    ++pos_;
                    if (!hex4(low) || low < 0xDC00u || low > 0xDFFFu) {
                        return false;
                    }
                    cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
                }
                append_utf8(out, cp);
                break;
            }
            default:
                return false;
            }
        }
        return false;  // Unterminated.
    }

    bool number(std::string& out)
    {
        const std::size_t start = pos_;
        if (peek() == '-') {
            ++pos_;
        }
        if (peek() == '0') {
            ++pos_;
        } else if (is_digit(peek())) {
            while (is_digit(peek())) {
                ++pos_;
            }
        } else {
            return false;
        }
        if (peek() == '.') {
            ++pos_;
            if (!is_digit(peek())) {
                return false;
            }
            while (is_digit(peek())) {
                ++pos_;
            }
        }
        if (peek() == 'e' || peek() == 'E') {
            ++pos_;
            if (peek() == '+' || peek() == '-') {
                ++pos_;
            }
            if (!is_digit(peek())) {
                return false;
            }
            while (is_digit(peek())) {
                ++pos_;
            }
        }
        out.assign(text_.substr(start, pos_ - start));
        return true;
    }

    std::string_view text_;
    std::size_t pos_ = 0;
};

// ---------------------------------------------------------------------------
// Strict JSON writer
// ---------------------------------------------------------------------------

void append_json_string(std::string& out, std::string_view s)
{
    constexpr char hex[] = {'0', '1', '2', '3', '4', '5', '6', '7',
                            '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    out.push_back('"');
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (u < 0x20u) {
            out.push_back('\\');
            out.push_back('u');
            out.push_back('0');
            out.push_back('0');
            out.push_back(hex[u >> 4]);
            out.push_back(hex[u & 0x0Fu]);
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
}

class ObjectWriter {
  public:
    explicit ObjectWriter(std::string& out) : out_{out} { out_.push_back('{'); }

    void string_member(std::string_view name, std::string_view value)
    {
        key(name);
        append_json_string(out_, value);
    }

    // `value` must already be a valid JSON number.
    void number_member(std::string_view name, std::string_view value)
    {
        key(name);
        out_.append(value);
    }

    void close() { out_.push_back('}'); }

  private:
    void key(std::string_view name)
    {
        if (!first_) {
            out_.push_back(',');
        }
        first_ = false;
        append_json_string(out_, name);
        out_.push_back(':');
    }

    std::string& out_;
    bool first_ = true;
};

// ---------------------------------------------------------------------------
// Field readers
// ---------------------------------------------------------------------------

XtsResult<const Json*> field(const Json& object, std::string_view name, Json::Kind kind)
{
    const Json* m = object.member(name);
    if (m == nullptr) {
        return XtsRestError::FIELD_MISSING;
    }
    if (m->kind != kind) {
        return XtsRestError::FIELD_TYPE_MISMATCH;
    }
    return m;
}

// Decimal digits only (at least one), within std::uint64_t.
std::optional<std::uint64_t> decimal_of(std::string_view text) noexcept
{
    if (text.empty()) {
        return std::nullopt;
    }
    std::uint64_t n = 0;
    for (const char c : text) {
        if (!is_digit(c)) {
            return std::nullopt;
        }
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (n > (std::numeric_limits<std::uint64_t>::max() - digit) / 10u) {
            return std::nullopt;
        }
        n = n * 10u + digit;
    }
    return n;
}

// A JSON integer without sign, fraction, or exponent.
std::optional<std::uint64_t> unsigned_of(const Json& v) noexcept
{
    if (v.kind != Json::Kind::NUMBER) {
        return std::nullopt;
    }
    return decimal_of(v.text);
}

XtsResult<std::uint64_t> unsigned_field(const Json& object, std::string_view name)
{
    const auto f = field(object, name, Json::Kind::NUMBER);
    if (!f.has_value()) {
        return f.error();
    }
    const auto n = unsigned_of(*f.value());
    if (!n) {
        return XtsRestError::FIELD_VALUE_INVALID;
    }
    return *n;
}

XtsResult<d::Quantity> quantity_field(const Json& object, std::string_view name)
{
    const auto n = unsigned_field(object, name);
    if (!n.has_value()) {
        return n.error();
    }
    if (n.value() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return XtsRestError::FIELD_VALUE_INVALID;
    }
    return d::Quantity{static_cast<std::int64_t>(n.value())};
}

// A positive price, exact to four decimal places, written as a JSON number
// or as a string holding one (no exponent; nothing rounded).
XtsResult<d::Price> price_field(const Json& object, std::string_view name)
{
    const Json* m = object.member(name);
    if (m == nullptr) {
        return XtsRestError::FIELD_MISSING;
    }
    if (m->kind != Json::Kind::NUMBER && m->kind != Json::Kind::STRING) {
        return XtsRestError::FIELD_TYPE_MISMATCH;
    }
    const auto p = d::Price::parse(m->text);
    if (!p || p->units() <= 0) {
        return XtsRestError::FIELD_VALUE_INVALID;
    }
    return *p;
}

// Canonical decimal text of a positive venue order ID, written as a JSON
// integer (before change log 1.160) or as a JSON string of decimal digits with
// no sign, no leading zero, and no other character (1.160 and later; TPLAT-087).
// Both forms of one value give the same text.
XtsResult<d::ExternalOrderId> app_order_id_field(const Json& object)
{
    const Json* m = object.member(w::app_order_id_response);
    if (m == nullptr) {
        return XtsRestError::FIELD_MISSING;
    }
    std::optional<std::uint64_t> n;
    if (m->kind == Json::Kind::NUMBER) {
        n = unsigned_of(*m);
    } else if (m->kind == Json::Kind::STRING) {
        if (!m->text.empty() && m->text.front() != '0') {
            n = decimal_of(m->text);
        }
    } else {
        return XtsRestError::FIELD_TYPE_MISMATCH;
    }
    if (!n || *n == 0) {
        return XtsRestError::FIELD_VALUE_INVALID;
    }
    const auto id = d::ExternalOrderId::create(std::to_string(*n));
    if (!id) {
        return XtsRestError::FIELD_VALUE_INVALID;
    }
    return *id;
}

// The response body as JSON: a response with the success status, within the
// size limit, valid UTF-8, and strict JSON.
XtsResult<Json> response_json(const HttpResult& result, std::size_t max_body_bytes)
{
    if (!result.has_response()) {
        return result.failure() == TransportFailure::NOT_SENT
                   ? XtsRestError::TRANSPORT_NOT_SENT
                   : XtsRestError::TRANSPORT_OUTCOME_UNKNOWN;
    }
    const HttpResponse& response = result.response();
    if (response.status != http_status_success) {
        return XtsRestError::HTTP_STATUS_UNEXPECTED;
    }
    if (response.body.size() > max_body_bytes) {
        return XtsRestError::BODY_TOO_LARGE;
    }
    if (!valid_utf8(response.body)) {
        return XtsRestError::BODY_MALFORMED;
    }
    Json root;
    JsonReader reader{response.body};
    if (!reader.read(root)) {
        return XtsRestError::BODY_MALFORMED;
    }
    return root;
}

// The envelope's result member, after checking the success marker.
XtsResult<const Json*> success_result(const Json& root, Json::Kind result_kind)
{
    if (root.kind != Json::Kind::OBJECT) {
        return XtsRestError::FIELD_TYPE_MISMATCH;
    }
    const auto type = field(root, w::envelope_type, Json::Kind::STRING);
    if (!type.has_value()) {
        return type.error();
    }
    if (type.value()->text != w::envelope_success) {
        return XtsRestError::ENVELOPE_NOT_SUCCESS;
    }
    return field(root, w::envelope_result, result_kind);
}

std::optional<d::OrderState> state_of(std::string_view status) noexcept
{
    for (const XtsStatusMapping& m : xts_order_statuses) {
        if (m.wire == status) {
            return m.state;
        }
    }
    return std::nullopt;
}

// Quantities consistent with each other and with the reported state.
bool consistent(d::OrderState state, d::Quantity ordered, d::Quantity cumulative) noexcept
{
    if (!ordered.is_positive() || cumulative.is_negative() || cumulative > ordered) {
        return false;
    }
    switch (state) {
    case d::OrderState::SUBMISSION_PENDING:
    case d::OrderState::ACKNOWLEDGED:
    case d::OrderState::REJECTED:
        return cumulative.is_zero();
    case d::OrderState::PARTIALLY_FILLED:
        return cumulative.is_positive() && cumulative < ordered;
    case d::OrderState::FILLED:
        return cumulative == ordered;
    case d::OrderState::CANCEL_PENDING:
    case d::OrderState::CANCELLED:
    case d::OrderState::EXPIRED:
        return cumulative < ordered;
    default:
        return false;
    }
}

// ---------------------------------------------------------------------------
// Configuration checks
// ---------------------------------------------------------------------------

bool printable_token(std::string_view s, std::size_t max_size) noexcept
{
    if (s.empty() || s.size() > max_size) {
        return false;
    }
    for (const char c : s) {
        if (c < '!' || c > '~') {
            return false;
        }
    }
    return true;
}

bool valid_path(std::string_view s) noexcept
{
    return printable_token(s, max_path_size) && s.find('?') == std::string_view::npos &&
           s.find('#') == std::string_view::npos;
}

bool is_alnum(char c) noexcept
{
    return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool plain_value(std::string_view s) noexcept
{
    if (s.empty() || s.size() > max_plain_value_size) {
        return false;
    }
    for (const char c : s) {
        if (!is_alnum(c) && c != '_' && c != '-') {
            return false;
        }
    }
    return true;
}

bool valid_prefix(std::string_view s) noexcept
{
    if (s.empty() || s.size() > max_prefix_size) {
        return false;
    }
    for (const char c : s) {
        if (!is_alnum(c)) {
            return false;
        }
    }
    return true;
}

std::optional<XtsRestError> config_error(const XtsRestConfig& c) noexcept
{
    if (!printable_token(c.base_uri, max_base_uri_size)) {
        return XtsRestError::CONFIG_BASE_URI_INVALID;
    }
    for (const std::string* path :
         {&c.session_path, &c.place_order_path, &c.cancel_order_path, &c.order_book_path}) {
        if (!valid_path(*path)) {
            return XtsRestError::CONFIG_PATH_INVALID;
        }
    }
    if (!plain_value(c.session_source) || !plain_value(c.exchange_segment) ||
        !plain_value(c.product_type) || !valid_prefix(c.order_identifier_prefix)) {
        return XtsRestError::CONFIG_VALUE_INVALID;
    }
    if (c.order_identifier_max_length > max_identifier_length ||
        c.order_identifier_max_length < c.order_identifier_prefix.size() + order_id_max_digits) {
        return XtsRestError::CONFIG_IDENTIFIER_LENGTH_INVALID;
    }
    if (c.instruments.empty()) {
        return XtsRestError::CONFIG_INSTRUMENTS_INVALID;
    }
    for (std::size_t i = 0; i < c.instruments.size(); ++i) {
        const XtsInstrumentMapping& m = c.instruments[i];
        if (!m.instrument.is_valid() || m.exchange_instrument_id == 0) {
            return XtsRestError::CONFIG_INSTRUMENTS_INVALID;
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (c.instruments[j].instrument == m.instrument ||
                c.instruments[j].exchange_instrument_id == m.exchange_instrument_id) {
                return XtsRestError::CONFIG_INSTRUMENTS_INVALID;
            }
        }
    }
    if (c.max_body_bytes == 0 || c.max_body_bytes > max_body_limit) {
        return XtsRestError::CONFIG_BODY_LIMIT_INVALID;
    }
    return std::nullopt;
}

bool all_digits(std::string_view s) noexcept
{
    if (s.empty()) {
        return false;
    }
    for (const char c : s) {
        if (!is_digit(c)) {
            return false;
        }
    }
    return true;
}

HttpHeader session_header(const std::string& token)
{
    return HttpHeader{std::string{w::authorization_header}, token};
}

HttpHeader json_content_header()
{
    return HttpHeader{std::string{w::content_type_header}, std::string{w::content_type_json}};
}

}  // namespace

// ---------------------------------------------------------------------------
// Translator
// ---------------------------------------------------------------------------

XtsOrderLookup find_order(const XtsOrderBook& book, domain::OrderId client_order_id) noexcept
{
    for (const XtsOrderRecord& r : book.records) {
        if (r.client_order_id == client_order_id) {
            return XtsOrderLookup{XtsLookupStatus::FOUND, r};
        }
    }
    return XtsOrderLookup{XtsLookupStatus::NOT_FOUND, std::nullopt};
}

XtsResult<XtsRestTranslator> XtsRestTranslator::create(XtsRestConfig config,
                                                       const domain::Clock& clock) noexcept
{
    if (const auto error = config_error(config)) {
        return *error;
    }
    return XtsRestTranslator{std::move(config), clock};
}

XtsResult<domain::Timestamp> XtsRestTranslator::observe() noexcept
{
    if (failed_) {
        return XtsRestError::TRANSLATOR_FAILED;
    }
    const domain::Timestamp now = clock_->now();
    if (last_reading_ && now < *last_reading_) {
        failed_ = true;
        return XtsRestError::CLOCK_REGRESSION;
    }
    last_reading_ = now;
    return now;
}

std::optional<std::uint64_t>
XtsRestTranslator::exchange_instrument(domain::InstrumentId id) const noexcept
{
    for (const XtsInstrumentMapping& m : config_.instruments) {
        if (m.instrument == id) {
            return m.exchange_instrument_id;
        }
    }
    return std::nullopt;
}

std::optional<domain::OrderId>
XtsRestTranslator::client_order_id_of(std::string_view identifier) const noexcept
{
    const std::string_view prefix = config_.order_identifier_prefix;
    if (!identifier.starts_with(prefix)) {
        return std::nullopt;
    }
    const std::string_view digits = identifier.substr(prefix.size());
    // Canonical decimal only: the derivation never writes a leading zero.
    if (!all_digits(digits) || digits.size() > order_id_max_digits || digits.front() == '0') {
        return std::nullopt;
    }
    std::uint64_t n = 0;
    for (const char c : digits) {
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (n > (std::numeric_limits<std::uint64_t>::max() - digit) / 10u) {
            return std::nullopt;
        }
        n = n * 10u + digit;
    }
    return domain::OrderId{n};
}

XtsResult<std::string> XtsRestTranslator::order_identifier(domain::OrderId id) const noexcept
{
    if (!id.is_valid()) {
        return XtsRestError::FIELD_VALUE_INVALID;
    }
    try {
        return config_.order_identifier_prefix + std::to_string(id.value());
    } catch (...) {
        return XtsRestError::RESOURCE_EXHAUSTED;
    }
}

XtsResult<HttpRequest> XtsRestTranslator::session_request(const XtsAppKey& app_key,
                                                          const XtsSecretKey& secret_key) noexcept
{
    if (failed_) {
        return XtsRestError::TRANSLATOR_FAILED;
    }
    try {
        HttpRequest request{std::string{xts_operation::session},
                            HttpMethod::POST,
                            config_.base_uri + config_.session_path,
                            {json_content_header()},
                            {}};
        ObjectWriter body{request.body};
        body.string_member(w::app_key_field, app_key.value_);
        body.string_member(w::secret_key_field, secret_key.value_);
        body.string_member(w::source, config_.session_source);
        body.close();
        return request;
    } catch (...) {
        return XtsRestError::RESOURCE_EXHAUSTED;
    }
}

XtsResult<XtsSessionToken>
XtsRestTranslator::parse_session_response(const HttpResult& result) noexcept
{
    if (failed_) {
        return XtsRestError::TRANSLATOR_FAILED;
    }
    try {
        const auto root = response_json(result, config_.max_body_bytes);
        if (!root.has_value()) {
            return root.error();
        }
        const auto body = success_result(root.value(), Json::Kind::OBJECT);
        if (!body.has_value()) {
            return body.error();
        }
        const auto token = field(*body.value(), w::token, Json::Kind::STRING);
        if (!token.has_value()) {
            return token.error();
        }
        auto session = XtsSessionToken::create(token.value()->text);
        if (!session) {
            return XtsRestError::FIELD_VALUE_INVALID;
        }
        return std::move(*session);
    } catch (...) {
        return XtsRestError::RESOURCE_EXHAUSTED;
    }
}

XtsResult<HttpRequest>
XtsRestTranslator::place_order_request(const domain::ExecutionRequest& request,
                                       const XtsSessionToken& session) noexcept
{
    if (failed_) {
        return XtsRestError::TRANSLATOR_FAILED;
    }
    const domain::OrderTerms& terms = request.terms();
    const auto instrument = exchange_instrument(terms.instrument());
    if (!instrument) {
        return XtsRestError::INSTRUMENT_UNMAPPED;
    }
    std::string_view time_in_force;
    switch (terms.time_in_force()) {
    case domain::TimeInForce::DAY:
        time_in_force = w::time_in_force_day;
        break;
    case domain::TimeInForce::IOC:
        time_in_force = w::time_in_force_ioc;
        break;
    default:
        return XtsRestError::TIME_IN_FORCE_UNSUPPORTED;
    }
    const bool is_limit = terms.type() == domain::OrderType::LIMIT;
    if (is_limit && (!terms.limit_price() || terms.limit_price()->units() <= 0)) {
        return XtsRestError::ORDER_TERMS_UNSUPPORTED;
    }
    try {
        const auto identifier = order_identifier(request.client_order_id());
        if (!identifier.has_value()) {
            return identifier.error();
        }
        HttpRequest out{std::string{xts_operation::place_order},
                        HttpMethod::POST,
                        config_.base_uri + config_.place_order_path,
                        {json_content_header(), session_header(session.value_)},
                        {}};
        const std::string zero(1, '0');
        ObjectWriter body{out.body};
        body.string_member(w::exchange_segment, config_.exchange_segment);
        body.number_member(w::exchange_instrument_id, std::to_string(*instrument));
        body.string_member(w::product_type, config_.product_type);
        body.string_member(w::order_type, is_limit ? w::order_type_limit : w::order_type_market);
        body.string_member(w::order_side,
                           terms.side() == domain::Side::BUY ? w::side_buy : w::side_sell);
        body.string_member(w::time_in_force, time_in_force);
        body.number_member(w::disclosed_quantity, zero);
        body.number_member(w::order_quantity, std::to_string(terms.quantity().value()));
        body.number_member(w::limit_price, is_limit ? terms.limit_price()->to_string() : zero);
        body.number_member(w::stop_price, zero);
        body.string_member(w::order_unique_identifier, identifier.value());
        body.close();
        return out;
    } catch (...) {
        return XtsRestError::RESOURCE_EXHAUSTED;
    }
}

PlaceOrderResult XtsRestTranslator::parse_place_order_response(domain::OrderId client_order_id,
                                                               const HttpResult& result) noexcept
{
    const auto now = observe();
    const std::optional<domain::Timestamp> at =
        now.has_value() ? std::optional<domain::Timestamp>{now.value()} : std::nullopt;
    auto unknown = [&at](XtsRestError fault) {
        return PlaceOrderResult{SendOutcome::OUTCOME_UNKNOWN, std::nullopt, fault, at};
    };
    // Only the transport can know that nothing was sent.
    if (!result.has_response() && result.failure() == TransportFailure::NOT_SENT) {
        return PlaceOrderResult{SendOutcome::NOT_SENT, std::nullopt,
                                XtsRestError::TRANSPORT_NOT_SENT, at};
    }
    if (!now.has_value()) {
        return unknown(now.error());
    }
    try {
        const auto identifier = order_identifier(client_order_id);
        if (!identifier.has_value()) {
            return unknown(identifier.error());
        }
        const auto root = response_json(result, config_.max_body_bytes);
        if (!root.has_value()) {
            return unknown(root.error());
        }
        const auto body = success_result(root.value(), Json::Kind::OBJECT);
        if (!body.has_value()) {
            return unknown(body.error());
        }
        const auto app_order_id = app_order_id_field(*body.value());
        if (!app_order_id.has_value()) {
            return unknown(app_order_id.error());
        }
        // An echoed client identifier must be the one sent.
        if (const Json* echo = body.value()->member(w::book_order_unique_identifier)) {
            if (echo->kind != Json::Kind::STRING) {
                return unknown(XtsRestError::FIELD_TYPE_MISMATCH);
            }
            if (echo->text != identifier.value()) {
                return unknown(XtsRestError::IDENTIFIER_MISMATCH);
            }
        }
        return PlaceOrderResult{SendOutcome::ACCEPTED, app_order_id.value(), std::nullopt, at};
    } catch (...) {
        return unknown(XtsRestError::RESOURCE_EXHAUSTED);
    }
}

XtsResult<HttpRequest>
XtsRestTranslator::cancel_order_request(domain::OrderId client_order_id,
                                        const domain::ExternalOrderId& app_order_id,
                                        const XtsSessionToken& session) noexcept
{
    if (failed_) {
        return XtsRestError::TRANSLATOR_FAILED;
    }
    // Venue order IDs are canonical decimals (as parse_place_order_response
    // writes them), so the query needs no escaping.
    if (!all_digits(app_order_id.view()) || app_order_id.view().front() == '0') {
        return XtsRestError::FIELD_VALUE_INVALID;
    }
    try {
        const auto identifier = order_identifier(client_order_id);
        if (!identifier.has_value()) {
            return identifier.error();
        }
        std::string target = config_.base_uri + config_.cancel_order_path;
        target.push_back('?');
        target.append(w::app_order_id_query);
        target.push_back('=');
        target.append(app_order_id.view());
        target.push_back('&');
        target.append(w::order_unique_identifier);
        target.push_back('=');
        target.append(identifier.value());
        return HttpRequest{std::string{xts_operation::cancel_order},
                           HttpMethod::DELETE_,
                           std::move(target),
                           {session_header(session.value_)},
                           {}};
    } catch (...) {
        return XtsRestError::RESOURCE_EXHAUSTED;
    }
}

CancelOrderResult
XtsRestTranslator::parse_cancel_order_response(const domain::ExternalOrderId& app_order_id,
                                               const HttpResult& result) noexcept
{
    const auto now = observe();
    const std::optional<domain::Timestamp> at =
        now.has_value() ? std::optional<domain::Timestamp>{now.value()} : std::nullopt;
    auto unknown = [&at](XtsRestError fault) {
        return CancelOrderResult{SendOutcome::OUTCOME_UNKNOWN, fault, at};
    };
    if (!result.has_response() && result.failure() == TransportFailure::NOT_SENT) {
        return CancelOrderResult{SendOutcome::NOT_SENT, XtsRestError::TRANSPORT_NOT_SENT, at};
    }
    if (!now.has_value()) {
        return unknown(now.error());
    }
    try {
        const auto root = response_json(result, config_.max_body_bytes);
        if (!root.has_value()) {
            return unknown(root.error());
        }
        const auto body = success_result(root.value(), Json::Kind::OBJECT);
        if (!body.has_value()) {
            return unknown(body.error());
        }
        const auto echoed = app_order_id_field(*body.value());
        if (!echoed.has_value()) {
            return unknown(echoed.error());
        }
        if (!(echoed.value() == app_order_id)) {
            return unknown(XtsRestError::IDENTIFIER_MISMATCH);
        }
        return CancelOrderResult{SendOutcome::ACCEPTED, std::nullopt, at};
    } catch (...) {
        return unknown(XtsRestError::RESOURCE_EXHAUSTED);
    }
}

XtsResult<HttpRequest>
XtsRestTranslator::order_book_request(const XtsSessionToken& session) noexcept
{
    if (failed_) {
        return XtsRestError::TRANSLATOR_FAILED;
    }
    try {
        return HttpRequest{std::string{xts_operation::order_book},
                           HttpMethod::GET,
                           config_.base_uri + config_.order_book_path,
                           {session_header(session.value_)},
                           {}};
    } catch (...) {
        return XtsRestError::RESOURCE_EXHAUSTED;
    }
}

XtsResult<XtsOrderBook>
XtsRestTranslator::parse_order_book_response(const HttpResult& result) noexcept
{
    const auto now = observe();
    if (!now.has_value()) {
        return now.error();
    }
    try {
        const auto root = response_json(result, config_.max_body_bytes);
        if (!root.has_value()) {
            return root.error();
        }
        const auto body = success_result(root.value(), Json::Kind::ARRAY);
        if (!body.has_value()) {
            return body.error();
        }
        XtsOrderBook book{now.value(), {}};
        book.records.reserve(body.value()->items.size());
        for (const Json& item : body.value()->items) {
            if (item.kind != Json::Kind::OBJECT) {
                return XtsRestError::FIELD_TYPE_MISMATCH;
            }
            const auto app_order_id = app_order_id_field(item);
            if (!app_order_id.has_value()) {
                return app_order_id.error();
            }
            const auto identifier =
                field(item, w::book_order_unique_identifier, Json::Kind::STRING);
            if (!identifier.has_value()) {
                return identifier.error();
            }
            const auto status = field(item, w::book_order_status, Json::Kind::STRING);
            if (!status.has_value()) {
                return status.error();
            }
            const auto state = state_of(status.value()->text);
            if (!state) {
                return XtsRestError::STATUS_UNKNOWN;
            }
            const auto ordered = quantity_field(item, w::book_order_quantity);
            if (!ordered.has_value()) {
                return ordered.error();
            }
            const auto cumulative = quantity_field(item, w::book_cumulative_quantity);
            if (!cumulative.has_value()) {
                return cumulative.error();
            }
            if (!consistent(*state, ordered.value(), cumulative.value())) {
                return XtsRestError::RECORD_INCONSISTENT;
            }
            std::optional<d::Price> average;
            if (cumulative.value().is_positive()) {
                const auto price = price_field(item, w::book_average_price);
                if (!price.has_value()) {
                    return price.error();
                }
                average = price.value();
            }
            XtsOrderRecord record{app_order_id.value(),
                                  client_order_id_of(identifier.value()->text),
                                  *state,
                                  ordered.value(),
                                  cumulative.value(),
                                  average};
            for (const XtsOrderRecord& seen : book.records) {
                if (seen.app_order_id == record.app_order_id ||
                    (record.client_order_id && seen.client_order_id == record.client_order_id)) {
                    return XtsRestError::DUPLICATE_ORDER_RECORD;
                }
            }
            book.records.push_back(std::move(record));
        }
        return book;
    } catch (...) {
        return XtsRestError::RESOURCE_EXHAUSTED;
    }
}

}  // namespace trading_platform::adapters
