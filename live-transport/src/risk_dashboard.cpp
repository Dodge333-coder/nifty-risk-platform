#include <live_transport/risk_dashboard.hpp>

#include <live_transport/endpoint.hpp>
#include <live_transport/redaction.hpp>
#include <live_transport/strategy_drill.hpp>

#include <trading_platform/adapters/dhan_market_data_adapter.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <set>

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
constexpr double sqrt2 = 1.4142135623730950488;
constexpr double inv_sqrt_2pi = 0.39894228040143267794;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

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

std::optional<std::uint64_t> parse_unsigned(std::string_view text, std::size_t max_digits) noexcept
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

// A plain decimal: optional '-', digits, optional '.' and digits. No
// exponent, no sign other than '-', no space; finite.
std::optional<double> parse_decimal(std::string_view text) noexcept
{
    if (text.empty() || text.size() > 40) {
        return std::nullopt;
    }
    std::size_t i = text.front() == '-' ? 1 : 0;
    std::size_t digits = 0;
    bool dot = false;
    for (; i < text.size(); ++i) {
        const char c = text[i];
        if (c >= '0' && c <= '9') {
            ++digits;
        } else if (c == '.' && !dot && digits > 0) {
            dot = true;
        } else {
            return std::nullopt;
        }
    }
    if (digits == 0 || text.back() == '.') {
        return std::nullopt;
    }
    double value = 0.0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || end != text.data() + text.size() || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

// days_from_civil (proleptic Gregorian), 1970-01-01 is day 0.
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) noexcept
{
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned mp = m > 2 ? m - 3 : m + 9;
    const unsigned doy = (153 * mp + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

struct Civil {
    std::int64_t year;
    unsigned month;
    unsigned day;
};

Civil civil_from_days(std::int64_t z) noexcept
{
    z += 719468;
    const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t y = static_cast<std::int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    return Civil{y + (m <= 2 ? 1 : 0), m, d};
}

std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept
{
    std::int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) {
        --q;
    }
    return q;
}

// ---------------------------------------------------------------------------
// Strict JSON document (RFC 8259), bounded
// ---------------------------------------------------------------------------

struct JsonValue {
    enum class Kind : std::uint8_t { NUL, BOOLEAN, NUMBER, STRING, ARRAY, OBJECT };
    Kind kind{Kind::NUL};
    bool boolean{false};
    std::string text;  // A number's text, or a decoded string.
    std::vector<JsonValue> items;
    std::vector<std::string> names;  // Object member names, parallel to items.
};

class JsonParser {
  public:
    explicit JsonParser(std::string_view text) noexcept : s_{text} {}

    // Throws std::bad_alloc only.
    std::variant<JsonValue, RiskParseErrorKind> run()
    {
        if (s_.size() > max_response_body_bytes) {
            return RiskParseErrorKind::TOO_LARGE;
        }
        JsonValue root;
        if (value(root, 0)) {
            skip_ws();
            if (pos_ != s_.size()) {
                fail(RiskParseErrorKind::MALFORMED);
            }
        }
        if (error_) {
            return *error_;
        }
        return root;
    }

  private:
    bool fail(RiskParseErrorKind e) noexcept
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

    bool value(JsonValue& out, std::size_t depth)
    {
        skip_ws();
        if (at_end()) {
            return fail(RiskParseErrorKind::MALFORMED);
        }
        const char c = peek();
        if (c == '{') {
            out.kind = JsonValue::Kind::OBJECT;
            return object(out, depth + 1);
        }
        if (c == '[') {
            out.kind = JsonValue::Kind::ARRAY;
            return array(out, depth + 1);
        }
        if (c == '"') {
            out.kind = JsonValue::Kind::STRING;
            return string(out.text);
        }
        if (c == 't') {
            out.kind = JsonValue::Kind::BOOLEAN;
            out.boolean = true;
            return literal("true");
        }
        if (c == 'f') {
            out.kind = JsonValue::Kind::BOOLEAN;
            return literal("false");
        }
        if (c == 'n') {
            out.kind = JsonValue::Kind::NUL;
            return literal("null");
        }
        out.kind = JsonValue::Kind::NUMBER;
        return number(out.text);
    }

    bool object(JsonValue& out, std::size_t depth)
    {
        if (depth > risk_json_max_depth) {
            return fail(RiskParseErrorKind::TOO_DEEP);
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
                return fail(RiskParseErrorKind::MALFORMED);
            }
            std::string name;
            if (!string(name)) {
                return false;
            }
            if (!seen.insert(name).second) {
                return fail(RiskParseErrorKind::MALFORMED);  // Duplicate member name.
            }
            skip_ws();
            if (at_end() || peek() != ':') {
                return fail(RiskParseErrorKind::MALFORMED);
            }
            ++pos_;
            out.names.push_back(std::move(name));
            out.items.emplace_back();
            if (!value(out.items.back(), depth)) {
                return false;
            }
            skip_ws();
            if (at_end()) {
                return fail(RiskParseErrorKind::MALFORMED);
            }
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == '}') {
                ++pos_;
                return true;
            }
            return fail(RiskParseErrorKind::MALFORMED);
        }
    }

    bool array(JsonValue& out, std::size_t depth)
    {
        if (depth > risk_json_max_depth) {
            return fail(RiskParseErrorKind::TOO_DEEP);
        }
        ++pos_;  // '['
        skip_ws();
        if (!at_end() && peek() == ']') {
            ++pos_;
            return true;
        }
        for (;;) {
            out.items.emplace_back();
            if (!value(out.items.back(), depth)) {
                return false;
            }
            skip_ws();
            if (at_end()) {
                return fail(RiskParseErrorKind::MALFORMED);
            }
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                ++pos_;
                return true;
            }
            return fail(RiskParseErrorKind::MALFORMED);
        }
    }

    bool hex4(std::uint32_t& out) noexcept
    {
        if (s_.size() - pos_ < 4) {
            return fail(RiskParseErrorKind::MALFORMED);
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
                return fail(RiskParseErrorKind::MALFORMED);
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

    // One UTF-8 encoded character (RFC 3629).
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
            return fail(RiskParseErrorKind::MALFORMED);
        }
        if (s_.size() - pos_ <= extra) {
            return fail(RiskParseErrorKind::MALFORMED);
        }
        for (std::size_t i = 1; i <= extra; ++i) {
            const unsigned char ci = byte(pos_ + i);
            const unsigned char lo = i == 1 ? low : static_cast<unsigned char>(0x80);
            const unsigned char hi = i == 1 ? high : static_cast<unsigned char>(0xBF);
            if (ci < lo || ci > hi) {
                return fail(RiskParseErrorKind::MALFORMED);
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
                return fail(RiskParseErrorKind::MALFORMED);
            }
            const auto c = static_cast<unsigned char>(peek());
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (c < 0x20) {
                return fail(RiskParseErrorKind::MALFORMED);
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
                return fail(RiskParseErrorKind::MALFORMED);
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
                    return fail(RiskParseErrorKind::MALFORMED);  // Lone low surrogate.
                }
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    std::uint32_t low = 0;
                    if (s_.size() - pos_ < 2 || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') {
                        return fail(RiskParseErrorKind::MALFORMED);
                    }
                    pos_ += 2;
                    if (!hex4(low)) {
                        return false;
                    }
                    if (low < 0xDC00 || low > 0xDFFF) {
                        return fail(RiskParseErrorKind::MALFORMED);
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                }
                append_utf8(out, cp);
                break;
            }
            default:
                return fail(RiskParseErrorKind::MALFORMED);
            }
        }
    }

    bool digits() noexcept
    {
        const std::size_t start = pos_;
        while (!at_end() && peek() >= '0' && peek() <= '9') {
            ++pos_;
        }
        return pos_ != start || fail(RiskParseErrorKind::MALFORMED);
    }

    bool number(std::string& out)
    {
        const std::size_t start = pos_;
        if (peek() == '-') {
            ++pos_;
        }
        if (at_end()) {
            return fail(RiskParseErrorKind::MALFORMED);
        }
        if (peek() == '0') {
            ++pos_;
        } else if (peek() >= '1' && peek() <= '9') {
            digits();
        } else {
            return fail(RiskParseErrorKind::MALFORMED);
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
            return fail(RiskParseErrorKind::MALFORMED);
        }
        pos_ += word.size();
        return true;
    }

    std::string_view s_;
    std::size_t pos_{0};
    std::optional<RiskParseErrorKind> error_;
};

const JsonValue* member(const JsonValue& object, std::string_view name) noexcept
{
    if (object.kind != JsonValue::Kind::OBJECT) {
        return nullptr;
    }
    for (std::size_t i = 0; i < object.names.size(); ++i) {
        if (object.names[i] == name) {
            return &object.items[i];
        }
    }
    return nullptr;
}

// Follows `path` from `root`: a segment names an object member, or, on an
// array, a decimal index. nullptr if any step is missing.
const JsonValue* follow(const JsonValue& root, std::span<const std::string> path) noexcept
{
    const JsonValue* at = &root;
    for (const std::string& segment : path) {
        if (at->kind == JsonValue::Kind::OBJECT) {
            at = member(*at, segment);
        } else if (at->kind == JsonValue::Kind::ARRAY) {
            const std::optional<std::uint64_t> index = parse_unsigned(segment, 6);
            if (!index || *index >= at->items.size()) {
                return nullptr;
            }
            at = &at->items[static_cast<std::size_t>(*index)];
        } else {
            return nullptr;
        }
        if (at == nullptr) {
            return nullptr;
        }
    }
    return at;
}

// A number, or a string that holds a plain decimal.
std::optional<double> number_of(const JsonValue& v) noexcept
{
    if (v.kind == JsonValue::Kind::NUMBER) {
        double value = 0.0;
        const auto [end, ec] =
            std::from_chars(v.text.data(), v.text.data() + v.text.size(), value);
        if (ec != std::errc{} || end != v.text.data() + v.text.size() || !std::isfinite(value)) {
            return std::nullopt;
        }
        return value;
    }
    if (v.kind == JsonValue::Kind::STRING) {
        return parse_decimal(v.text);
    }
    return std::nullopt;
}

// An integral number (as a number or a decimal string) of at most 1e15.
std::optional<std::int64_t> integer_of(const JsonValue& v) noexcept
{
    const std::optional<double> d = number_of(v);
    if (!d || std::fabs(*d) > 1e15 || std::floor(*d) != *d) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(*d);
}

std::variant<JsonValue, RiskParseErrorKind> parse_document(std::string_view body)
{
    JsonParser parser{body};
    return parser.run();
}

// Reads an optional field: absent, null, "", "-" or "NaN" is nullopt (the
// broker's intraday view sends "NaN" for a figure that does not apply, e.g.
// the buy average of a sell-only row); anything else
// must convert, or the row fails.
template <typename T, typename Convert>
bool read_optional(const JsonValue& row, const std::string& name, std::optional<T>& out,
                   Convert convert) noexcept
{
    const JsonValue* v = member(row, name);
    if (v == nullptr || v->kind == JsonValue::Kind::NUL) {
        out.reset();
        return true;
    }
    if (v->kind == JsonValue::Kind::STRING) {
        const std::size_t first = v->text.find_first_not_of(" \t");
        const std::size_t last = v->text.find_last_not_of(" \t");
        const std::string_view t =
            first == std::string::npos ? std::string_view{}
                                       : std::string_view{v->text}.substr(first, last - first + 1);
        if (t.empty() || t == "-" || t == "NaN" || t == "nan" || t == "NAN") {
            out.reset();
            return true;
        }
    }
    out = convert(*v);
    return out.has_value();
}

std::optional<std::string> text_of(const JsonValue& v)
{
    if (v.kind == JsonValue::Kind::STRING || v.kind == JsonValue::Kind::NUMBER) {
        return v.text;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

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

std::optional<std::vector<std::string>> parse_path_text(std::string_view text)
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

std::variant<std::vector<std::string>, ConfigError>
read_path(const ConfigSource& source, std::string_view key, bool root_allowed)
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
    std::optional<std::vector<std::string>> path = parse_path_text(*raw);
    if (!path) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key}};
    }
    return std::move(*path);
}

// "name:value,..." of protocol identifiers, names unique; absent is empty.
std::variant<std::vector<std::pair<std::string, std::string>>, ConfigError>
read_static_params(const ConfigSource& source, std::string_view key)
{
    std::vector<std::pair<std::string, std::string>> out;
    const std::optional<std::string> raw = source.get(key);
    if (!raw) {
        return out;
    }
    const ConfigError invalid{ConfigErrorKind::INVALID_VALUE, std::string{key}};
    const std::vector<std::string_view> pairs = split(*raw, ',');
    if (raw->empty() || pairs.size() > max_risk_static_params) {
        return invalid;
    }
    std::set<std::string, std::less<>> names;
    for (const std::string_view pair : pairs) {
        const std::vector<std::string_view> parts = split(pair, ':');
        if (parts.size() != 2 || !is_protocol_identifier(parts[0]) ||
            !is_protocol_identifier(parts[1]) || !names.emplace(parts[0]).second) {
            return invalid;
        }
        out.emplace_back(std::string{parts[0]}, std::string{parts[1]});
    }
    return out;
}

std::variant<RiskVocabulary, ConfigError> load_vocabulary(const ConfigSource& source)
{
    RiskVocabulary v;
    auto positions = read_path(source, key_risk_positions_array_path, true);
    if (auto* e = std::get_if<ConfigError>(&positions)) {
        return *e;
    }
    v.positions_array_path = std::get<std::vector<std::string>>(std::move(positions));

    const std::pair<std::string_view, std::string*> fields[] = {
        {key_risk_field_instrument_id, &v.instrument_id_field},
        {key_risk_field_symbol, &v.symbol_field},
        {key_risk_field_segment, &v.segment_field},
        {key_risk_field_buy_qty, &v.buy_qty_field},
        {key_risk_field_sell_qty, &v.sell_qty_field},
        {key_risk_field_net_qty, &v.net_qty_field},
        {key_risk_field_buy_avg, &v.buy_avg_field},
        {key_risk_field_sell_avg, &v.sell_avg_field},
        {key_risk_field_net_avg, &v.net_avg_field},
        {key_risk_field_realized, &v.realized_field},
        {key_risk_field_unrealized, &v.unrealized_field},
    };
    std::set<std::string, std::less<>> names;
    for (const auto& [key, target] : fields) {
        auto name = read_identifier(source, key);
        if (auto* e = std::get_if<ConfigError>(&name)) {
            return *e;
        }
        *target = std::get<std::string>(std::move(name));
        if (!names.insert(*target).second) {
            return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{key}};
        }
    }

    auto available = read_path(source, key_risk_balance_available_path, false);
    if (auto* e = std::get_if<ConfigError>(&available)) {
        return *e;
    }
    v.available_path = std::get<std::vector<std::string>>(std::move(available));

    const std::optional<std::string> utilized = source.get(key_risk_balance_utilized_paths);
    if (!utilized || utilized->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{key_risk_balance_utilized_paths}};
    }
    const std::vector<std::string_view> utilized_parts = split(*utilized, ',');
    if (utilized_parts.size() > max_risk_utilized_paths) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE,
                           std::string{key_risk_balance_utilized_paths}};
    }
    for (const std::string_view part : utilized_parts) {
        std::optional<std::vector<std::string>> path = parse_path_text(part);
        if (!path) {
            return ConfigError{ConfigErrorKind::INVALID_VALUE,
                               std::string{key_risk_balance_utilized_paths}};
        }
        v.utilized_paths.push_back(std::move(*path));
    }

    if (source.get(key_risk_balance_collateral_path)) {
        auto collateral = read_path(source, key_risk_balance_collateral_path, false);
        if (auto* e = std::get_if<ConfigError>(&collateral)) {
            return *e;
        }
        v.collateral_path = std::get<std::vector<std::string>>(std::move(collateral));
    }

    auto positions_static = read_static_params(source, key_risk_positions_static_params);
    if (auto* e = std::get_if<ConfigError>(&positions_static)) {
        return *e;
    }
    v.positions_static_params =
        std::get<std::vector<std::pair<std::string, std::string>>>(std::move(positions_static));
    auto balance_static = read_static_params(source, key_risk_balance_static_params);
    if (auto* e = std::get_if<ConfigError>(&balance_static)) {
        return *e;
    }
    v.balance_static_params =
        std::get<std::vector<std::pair<std::string, std::string>>>(std::move(balance_static));
    auto day_static = read_static_params(source, key_risk_day_positions_static_params);
    if (auto* e = std::get_if<ConfigError>(&day_static)) {
        return *e;
    }
    v.day_positions_static_params =
        std::get<std::vector<std::pair<std::string, std::string>>>(std::move(day_static));

    if (source.get(key_risk_client_id_param)) {
        auto param = read_identifier(source, key_risk_client_id_param);
        if (auto* e = std::get_if<ConfigError>(&param)) {
            return *e;
        }
        v.client_id_param = std::get<std::string>(std::move(param));
    }

    if (const std::optional<std::string> raw = source.get(key_risk_balance_detail_paths)) {
        const ConfigError invalid{ConfigErrorKind::INVALID_VALUE,
                                  std::string{key_risk_balance_detail_paths}};
        const std::vector<std::string_view> items = split(*raw, ',');
        if (raw->empty() || items.size() > max_risk_detail_paths) {
            return invalid;
        }
        std::set<std::string, std::less<>> labels;
        for (const std::string_view item : items) {
            const std::size_t colon = item.find(':');
            if (colon == std::string_view::npos) {
                return invalid;
            }
            const std::string_view label = item.substr(0, colon);
            std::optional<std::vector<std::string>> path = parse_path_text(item.substr(colon + 1));
            if (!is_protocol_identifier(label) || !path || !labels.emplace(label).second) {
                return invalid;
            }
            v.detail_paths.emplace_back(std::string{label}, std::move(*path));
        }
    }
    return v;
}

// ---------------------------------------------------------------------------
// Fetch helpers
// ---------------------------------------------------------------------------

// Overwrites the body and every header value of a response this dashboard
// owns. HttpResult only hands out a const reference, but the object itself is
// not const (it is the caller's own local), so writing through it is well
// defined.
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

RiskFetchError transport_error(const HttpResult& result)
{
    return RiskFetchError{result.failure() == TransportFailure::NOT_SENT
                              ? RiskFetchErrorKind::TRANSPORT_NOT_SENT
                              : RiskFetchErrorKind::TRANSPORT_OUTCOME_UNKNOWN,
                          {},
                          {}};
}

}  // namespace

// ---------------------------------------------------------------------------
// Black-Scholes
// ---------------------------------------------------------------------------

double normal_cdf(double x) noexcept
{
    return 0.5 * std::erfc(-x / sqrt2);
}

double normal_pdf(double x) noexcept
{
    return inv_sqrt_2pi * std::exp(-0.5 * x * x);
}

std::optional<OptionGreeks> black_scholes(const OptionInputs& in) noexcept
{
    if (!std::isfinite(in.spot) || !std::isfinite(in.strike) || !std::isfinite(in.years) ||
        !std::isfinite(in.rate) || !std::isfinite(in.vol) || in.spot <= 0.0 || in.strike <= 0.0 ||
        in.years < 0.0 || in.vol < 0.0) {
        return std::nullopt;
    }
    const bool call = in.type == OptionType::CALL;
    const double discount = std::exp(-in.rate * in.years);
    const double k_disc = in.strike * discount;
    OptionGreeks g;
    const double sqrt_t = std::sqrt(in.years);
    const double sigma_sqrt_t = in.vol * sqrt_t;
    if (in.years == 0.0 || sigma_sqrt_t <= 0.0) {
        const double intrinsic_call = std::max(in.spot - k_disc, 0.0);
        const double intrinsic_put = std::max(k_disc - in.spot, 0.0);
        g.price = call ? intrinsic_call : intrinsic_put;
        double call_delta = 0.5;
        if (in.spot > k_disc) {
            call_delta = 1.0;
        } else if (in.spot < k_disc) {
            call_delta = 0.0;
        }
        g.delta = call ? call_delta : call_delta - 1.0;
        return g;
    }
    const double d1 =
        (std::log(in.spot / in.strike) + (in.rate + 0.5 * in.vol * in.vol) * in.years) /
        sigma_sqrt_t;
    const double d2 = d1 - sigma_sqrt_t;
    const double pdf = normal_pdf(d1);
    const double decay = -in.spot * pdf * in.vol / (2.0 * sqrt_t);
    if (call) {
        g.price = in.spot * normal_cdf(d1) - k_disc * normal_cdf(d2);
        g.delta = normal_cdf(d1);
        g.theta_per_day = (decay - in.rate * k_disc * normal_cdf(d2)) / risk_days_per_year;
    } else {
        g.price = k_disc * normal_cdf(-d2) - in.spot * normal_cdf(-d1);
        g.delta = normal_cdf(d1) - 1.0;
        g.theta_per_day = (decay + in.rate * k_disc * normal_cdf(-d2)) / risk_days_per_year;
    }
    g.gamma = pdf / (in.spot * sigma_sqrt_t);
    g.vega_per_pct = in.spot * pdf * sqrt_t / 100.0;
    return g;
}

std::optional<double> implied_vol(double price, const OptionInputs& in) noexcept
{
    if (!std::isfinite(price) || price <= 0.0 || !std::isfinite(in.years) || in.years <= 0.0) {
        return std::nullopt;
    }
    const auto price_at = [&](double v) -> std::optional<double> {
        OptionInputs x = in;
        x.vol = v;
        const std::optional<OptionGreeks> g = black_scholes(x);
        return g ? std::optional<double>{g->price} : std::nullopt;
    };
    double lo = 0.005;
    double hi = 4.0;
    const std::optional<double> p_lo = price_at(lo);
    const std::optional<double> p_hi = price_at(hi);
    if (!p_lo || !p_hi || price <= *p_lo || price >= *p_hi) {
        return std::nullopt;
    }
    for (int i = 0; i < 80; ++i) {  // price rises with vol
        const double mid = 0.5 * (lo + hi);
        const std::optional<double> p_mid = price_at(mid);
        if (!p_mid) {
            return std::nullopt;
        }
        (*p_mid < price ? lo : hi) = mid;
    }
    return 0.5 * (lo + hi);
}

// ---------------------------------------------------------------------------
// Calendar
// ---------------------------------------------------------------------------

std::optional<std::int64_t> expiry_close_utc_seconds(std::string_view date) noexcept
{
    try {
        const std::optional<std::string> checked = parse_master_date(date);
        if (!checked || date.size() != 10) {
            return std::nullopt;
        }
        const std::optional<std::uint64_t> y = parse_unsigned(date.substr(0, 4), 4);
        const std::optional<std::uint64_t> m = parse_unsigned(date.substr(5, 2), 2);
        const std::optional<std::uint64_t> d = parse_unsigned(date.substr(8, 2), 2);
        if (!y || !m || !d) {
            return std::nullopt;
        }
        const std::int64_t days = days_from_civil(static_cast<std::int64_t>(*y),
                                                  static_cast<unsigned>(*m),
                                                  static_cast<unsigned>(*d));
        // 15:30 IST is 10:00 UTC on the same date.
        return days * 86400 + 10 * 3600;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<double> years_to_expiry(std::int64_t now_utc_seconds,
                                      std::string_view expiry_date) noexcept
{
    const std::optional<std::int64_t> close = expiry_close_utc_seconds(expiry_date);
    if (!close) {
        return std::nullopt;
    }
    if (*close <= now_utc_seconds) {
        return 0.0;
    }
    const double hours = static_cast<double>(*close - now_utc_seconds) / 3600.0;
    return hours / risk_hours_per_year;
}

std::string format_ist(std::int64_t utc_seconds)
{
    const std::int64_t local = utc_seconds + ist_offset_seconds;
    const std::int64_t days = floor_div(local, 86400);
    const std::int64_t secs = local - days * 86400;
    const Civil c = civil_from_days(days);
    char text[40] = {};
    std::snprintf(text, sizeof text, "%04lld-%02u-%02u %02lld:%02lld:%02lld IST",
                  static_cast<long long>(c.year), c.month, c.day,
                  static_cast<long long>(secs / 3600), static_cast<long long>((secs / 60) % 60),
                  static_cast<long long>(secs % 60));
    return std::string{text};
}

std::string_view to_string(MarketStatus v) noexcept
{
    switch (v) {
    case MarketStatus::PRE_OPEN:
        return "PRE_OPEN";
    case MarketStatus::OPEN:
        return "OPEN";
    case MarketStatus::CLOSED:
        return "CLOSED";
    }
    return "INVALID";
}

MarketStatus market_status(std::int64_t utc_seconds) noexcept
{
    const std::int64_t local = utc_seconds + ist_offset_seconds;
    const std::int64_t days = floor_div(local, 86400);
    const std::int64_t secs = local - days * 86400;
    // 1970-01-01 was a Thursday; 0 is Sunday.
    const std::int64_t weekday = ((days % 7) + 7 + 4) % 7;
    if (weekday == 0 || weekday == 6) {
        return MarketStatus::CLOSED;
    }
    if (secs >= 9 * 3600 && secs < 9 * 3600 + 15 * 60) {
        return MarketStatus::PRE_OPEN;
    }
    if (secs >= 9 * 3600 + 15 * 60 && secs < 15 * 3600 + 30 * 60) {
        return MarketStatus::OPEN;
    }
    return MarketStatus::CLOSED;
}

std::optional<double> atm_strike(double spot, double step) noexcept
{
    if (!std::isfinite(spot) || !std::isfinite(step) || spot <= 0.0 || step <= 0.0) {
        return std::nullopt;
    }
    return std::floor(spot / step + 0.5) * step;
}

// ---------------------------------------------------------------------------
// Positions and margin
// ---------------------------------------------------------------------------

std::variant<RiskVocabulary, ConfigError> load_risk_vocabulary(const ConfigSource& source) noexcept
{
    try {
        return load_vocabulary(source);
    } catch (...) {
        return ConfigError{ConfigErrorKind::OUT_OF_MEMORY, {}};
    }
}

std::string_view to_string(RiskParseErrorKind v) noexcept
{
    switch (v) {
    case RiskParseErrorKind::MALFORMED:
        return "MALFORMED";
    case RiskParseErrorKind::TOO_DEEP:
        return "TOO_DEEP";
    case RiskParseErrorKind::TOO_LARGE:
        return "TOO_LARGE";
    case RiskParseErrorKind::NOT_FOUND:
        return "NOT_FOUND";
    case RiskParseErrorKind::WRONG_TYPE:
        return "WRONG_TYPE";
    case RiskParseErrorKind::VALUE_INVALID:
        return "VALUE_INVALID";
    case RiskParseErrorKind::TOO_MANY:
        return "TOO_MANY";
    case RiskParseErrorKind::OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    }
    return "INVALID";
}

std::variant<std::vector<RiskPosition>, RiskParseError>
parse_risk_positions(std::string_view body, const RiskVocabulary& v) noexcept
{
    try {
        auto parsed = parse_document(body);
        if (const auto* e = std::get_if<RiskParseErrorKind>(&parsed)) {
            return RiskParseError{*e, {}};
        }
        const JsonValue& root = std::get<JsonValue>(parsed);
        const JsonValue* array = follow(root, v.positions_array_path);
        if (array == nullptr) {
            return RiskParseError{RiskParseErrorKind::NOT_FOUND, {}};
        }
        if (array->kind != JsonValue::Kind::ARRAY) {
            return RiskParseError{RiskParseErrorKind::WRONG_TYPE, {}};
        }
        if (array->items.size() > max_risk_positions) {
            return RiskParseError{RiskParseErrorKind::TOO_MANY, {}};
        }
        std::vector<RiskPosition> out;
        out.reserve(array->items.size());
        for (std::size_t i = 0; i < array->items.size(); ++i) {
            const JsonValue& row = array->items[i];
            const auto row_error = [i](RiskParseErrorKind kind) { return RiskParseError{kind, i}; };
            if (row.kind != JsonValue::Kind::OBJECT) {
                return row_error(RiskParseErrorKind::WRONG_TYPE);
            }
            RiskPosition p;

            const JsonValue* id = member(row, v.instrument_id_field);
            if (id == nullptr || id->kind == JsonValue::Kind::NUL) {
                return row_error(RiskParseErrorKind::NOT_FOUND);
            }
            const std::optional<std::int64_t> id_value = integer_of(*id);
            if (!id_value || *id_value < 0 ||
                static_cast<std::uint64_t>(*id_value) > max_master_id) {
                RiskParseError e = row_error(RiskParseErrorKind::VALUE_INVALID);
                e.field = v.instrument_id_field;
                return e;
            }
            p.instrument_id = static_cast<std::uint64_t>(*id_value);

            const JsonValue* net = member(row, v.net_qty_field);
            if (net == nullptr || net->kind == JsonValue::Kind::NUL) {
                return row_error(RiskParseErrorKind::NOT_FOUND);
            }
            const std::optional<std::int64_t> net_value = integer_of(*net);
            if (!net_value) {
                RiskParseError e = row_error(RiskParseErrorKind::VALUE_INVALID);
                e.field = v.net_qty_field;
                return e;
            }
            p.net_qty = *net_value;

            std::optional<std::string> symbol;
            std::optional<std::string> segment;
            const auto text = [](const JsonValue& value) { return text_of(value); };
            const auto integer = [](const JsonValue& value) { return integer_of(value); };
            const auto number = [](const JsonValue& value) { return number_of(value); };
            const std::string* bad = nullptr;
            const auto check = [&bad](bool ok, const std::string& name) {
                if (!ok && bad == nullptr) {
                    bad = &name;
                }
            };
            check(read_optional(row, v.symbol_field, symbol, text), v.symbol_field);
            check(read_optional(row, v.segment_field, segment, text), v.segment_field);
            check(read_optional(row, v.buy_qty_field, p.buy_qty, integer), v.buy_qty_field);
            check(read_optional(row, v.sell_qty_field, p.sell_qty, integer), v.sell_qty_field);
            check(read_optional(row, v.buy_avg_field, p.buy_avg, number), v.buy_avg_field);
            check(read_optional(row, v.sell_avg_field, p.sell_avg, number), v.sell_avg_field);
            check(read_optional(row, v.net_avg_field, p.net_avg, number), v.net_avg_field);
            check(read_optional(row, v.realized_field, p.realized, number), v.realized_field);
            check(read_optional(row, v.unrealized_field, p.unrealized, number), v.unrealized_field);
            if (bad != nullptr) {
                RiskParseError e = row_error(RiskParseErrorKind::VALUE_INVALID);
                e.field = *bad;
                if (const JsonValue* bv = member(row, *bad)) {
                    e.field += " kind=" + std::to_string(static_cast<int>(bv->kind)) + " value='" +
                               bv->text.substr(0, 24) + "'";
                }
                return e;
            }
            p.symbol = symbol.value_or(std::string{});
            p.segment = segment.value_or(std::string{});
            out.push_back(std::move(p));
        }
        return out;
    } catch (...) {
        return RiskParseError{RiskParseErrorKind::OUT_OF_MEMORY, {}};
    }
}

std::variant<MarginSnapshot, RiskParseError>
parse_risk_margin(std::string_view body, const RiskVocabulary& v) noexcept
{
    try {
        auto parsed = parse_document(body);
        if (const auto* e = std::get_if<RiskParseErrorKind>(&parsed)) {
            return RiskParseError{*e, {}};
        }
        const JsonValue& root = std::get<JsonValue>(parsed);
        const auto read = [&root](std::span<const std::string> path,
                                  bool required) -> std::variant<std::optional<double>, RiskParseError> {
            const JsonValue* at = follow(root, path);
            if (at == nullptr || at->kind == JsonValue::Kind::NUL) {
                if (required) {
                    return RiskParseError{RiskParseErrorKind::NOT_FOUND, {}};
                }
                return std::optional<double>{};
            }
            const std::optional<double> value = number_of(*at);
            if (!value) {
                return RiskParseError{at->kind == JsonValue::Kind::NUMBER ||
                                              at->kind == JsonValue::Kind::STRING
                                          ? RiskParseErrorKind::VALUE_INVALID
                                          : RiskParseErrorKind::WRONG_TYPE,
                                      {}};
            }
            return value;
        };

        MarginSnapshot m;
        auto available = read(v.available_path, true);
        if (const auto* e = std::get_if<RiskParseError>(&available)) {
            return *e;
        }
        m.available = *std::get<std::optional<double>>(available);
        for (const std::vector<std::string>& path : v.utilized_paths) {
            auto part = read(path, true);
            if (const auto* e = std::get_if<RiskParseError>(&part)) {
                return *e;
            }
            m.utilized += *std::get<std::optional<double>>(part);
        }
        if (v.collateral_path) {
            auto collateral = read(*v.collateral_path, false);
            if (const auto* e = std::get_if<RiskParseError>(&collateral)) {
                return *e;
            }
            m.collateral = std::get<std::optional<double>>(collateral);
        }
        for (const auto& [label, path] : v.detail_paths) {
            // A detail never fails the balance: missing or unreadable is "-".
            const JsonValue* at = follow(root, path);
            m.details.emplace_back(label, at != nullptr ? number_of(*at) : std::nullopt);
        }
        return m;
    } catch (...) {
        return RiskParseError{RiskParseErrorKind::OUT_OF_MEMORY, {}};
    }
}

namespace {

void list_fields(const JsonValue& v, const std::string& path, std::vector<std::string>& out,
                 std::size_t depth)
{
    if (out.size() >= 2000 || depth > risk_json_max_depth) {
        return;
    }
    std::string_view type;
    switch (v.kind) {
    case JsonValue::Kind::NUL:
        type = "null";
        break;
    case JsonValue::Kind::BOOLEAN:
        type = "bool";
        break;
    case JsonValue::Kind::NUMBER:
        type = "number";
        break;
    case JsonValue::Kind::STRING:
        type = parse_decimal(v.text) ? "numeric-string" : "string";
        break;
    case JsonValue::Kind::ARRAY:
        type = "array";
        break;
    case JsonValue::Kind::OBJECT:
        type = "object";
        break;
    }
    if (!path.empty()) {
        std::string line = path;
        line.push_back(' ');
        line.append(type);
        if (v.kind == JsonValue::Kind::ARRAY) {
            line.append(" (");
            line.append(std::to_string(v.items.size()));
            line.append(" items)");
        }
        out.push_back(std::move(line));
    }
    const auto child = [&path](std::string_view name) {
        std::string c = path;
        if (!c.empty()) {
            c.push_back('.');
        }
        // Names are shown only as printable ASCII.
        for (const char ch : name) {
            c.push_back(ch >= ' ' && ch <= '~' ? ch : '?');
        }
        return c;
    };
    if (v.kind == JsonValue::Kind::OBJECT) {
        for (std::size_t i = 0; i < v.names.size(); ++i) {
            list_fields(v.items[i], child(v.names[i]), out, depth + 1);
        }
    } else if (v.kind == JsonValue::Kind::ARRAY && !v.items.empty()) {
        list_fields(v.items[0], child("0"), out, depth + 1);
    }
}

}  // namespace

std::variant<std::vector<std::string>, RiskParseError> list_json_fields(std::string_view body) noexcept
{
    try {
        auto parsed = parse_document(body);
        if (const auto* e = std::get_if<RiskParseErrorKind>(&parsed)) {
            return RiskParseError{*e, {}};
        }
        std::vector<std::string> out;
        list_fields(std::get<JsonValue>(parsed), std::string{}, out, 0);
        return out;
    } catch (...) {
        return RiskParseError{RiskParseErrorKind::OUT_OF_MEMORY, {}};
    }
}

std::optional<FeedPrice> read_feed_price(std::span<const std::uint8_t> bytes) noexcept
{
    namespace wire = trading_platform::adapters::dhan_feed_wire;
    if (bytes.size() < wire::header_size) {
        return std::nullopt;
    }
    const std::uint8_t code = bytes[wire::header_code_offset];
    std::size_t needed = 0;
    if (code == wire::code_ticker) {
        needed = wire::ticker_size;
    } else if (code == wire::code_quote) {
        needed = wire::quote_size;
    } else if (code == wire::code_full) {
        needed = wire::full_size;
    } else {
        return std::nullopt;
    }
    if (bytes.size() < needed || bytes.size() < wire::last_price_offset + 4) {
        return std::nullopt;
    }
    const auto u32 = [&bytes](std::size_t at) {
        return static_cast<std::uint32_t>(bytes[at]) | (static_cast<std::uint32_t>(bytes[at + 1]) << 8) |
               (static_cast<std::uint32_t>(bytes[at + 2]) << 16) |
               (static_cast<std::uint32_t>(bytes[at + 3]) << 24);
    };
    const std::uint32_t raw_id = u32(wire::header_security_offset);
    const std::uint32_t raw_price = u32(wire::last_price_offset);
    float price = 0.0F;
    std::memcpy(&price, &raw_price, sizeof price);
    if (!std::isfinite(price) || price <= 0.0F || raw_id > 2147483647U) {
        return std::nullopt;
    }
    FeedPrice out;
    out.exchange_segment = bytes[wire::header_segment_offset];
    out.security_id = static_cast<std::int32_t>(raw_id);
    // binary32 rupees, rounded to the nearest paisa.
    out.last_price = std::round(static_cast<double>(price) * 100.0) / 100.0;
    return out;
}

std::optional<std::uint16_t> read_feed_disconnect(std::span<const std::uint8_t> bytes) noexcept
{
    namespace wire = trading_platform::adapters::dhan_feed_wire;
    if (bytes.size() < wire::disconnect_size || bytes[wire::header_code_offset] != wire::code_disconnect) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(bytes[wire::disconnect_reason_offset] |
                                      (bytes[wire::disconnect_reason_offset + 1] << 8));
}

std::string_view feed_disconnect_meaning(std::uint16_t reason) noexcept
{
    switch (reason) {
    case 800:
        return "venue internal error";
    case 804:
        return "too many instruments";
    case 805:
        return "too many connections for this account";
    case 806:
        return "market data not subscribed for this account";
    case 807:
        return "access token expired";
    case 808:
        return "authentication failed";
    case 809:
        return "access token invalid";
    case 810:
        return "client id invalid";
    default:
        return "unknown reason";
    }
}

bool feed_disconnect_is_fatal(std::uint16_t reason) noexcept
{
    return reason >= 805 && reason <= 810;
}

// ---------------------------------------------------------------------------
// Spot
// ---------------------------------------------------------------------------

std::optional<SpotReading> parse_health_spot(std::string_view text) noexcept
{
    try {
        auto parsed = parse_document(text);
        const auto* root = std::get_if<JsonValue>(&parsed);
        if (root == nullptr) {
            return std::nullopt;
        }
        const JsonValue* ltp = member(*root, "current_nifty_ltp");
        if (ltp == nullptr || ltp->kind != JsonValue::Kind::NUMBER) {
            return std::nullopt;
        }
        const std::optional<double> spot = number_of(*ltp);
        if (!spot || *spot <= 0.0) {
            return std::nullopt;
        }
        SpotReading r;
        r.spot = *spot;
        const JsonValue* status = member(*root, "status");
        r.running = status != nullptr && status->kind == JsonValue::Kind::STRING &&
                    status->text == "running";
        const JsonValue* ns = member(*root, "current_nifty_ltp_utc_ns");
        if (ns != nullptr && ns->kind == JsonValue::Kind::NUMBER) {
            // Integer digits only: a double would lose nanoseconds.
            std::int64_t value = 0;
            const auto [end, ec] =
                std::from_chars(ns->text.data(), ns->text.data() + ns->text.size(), value);
            if (ec == std::errc{} && end == ns->text.data() + ns->text.size() && value > 0) {
                r.ltp_utc_ns = value;
            }
        }
        return r;
    } catch (...) {
        return std::nullopt;
    }
}

namespace {

// Integer digits only (a double would lose nanoseconds).
std::optional<std::int64_t> exact_int64(const JsonValue& v) noexcept
{
    if (v.kind != JsonValue::Kind::NUMBER) {
        return std::nullopt;
    }
    std::int64_t value = 0;
    const auto [end, ec] = std::from_chars(v.text.data(), v.text.data() + v.text.size(), value);
    if (ec != std::errc{} || end != v.text.data() + v.text.size()) {
        return std::nullopt;
    }
    return value;
}

}  // namespace

std::optional<RecorderSnapshot> parse_recorder_snapshot(std::string_view text) noexcept
{
    try {
        auto parsed = parse_document(text);
        const auto* root = std::get_if<JsonValue>(&parsed);
        if (root == nullptr) {
            return std::nullopt;
        }
        const JsonValue* schema = member(*root, "schema");
        if (schema == nullptr || schema->kind != JsonValue::Kind::STRING ||
            schema->text != "dhan_ltp_snapshot/1") {
            return std::nullopt;
        }
        const JsonValue* written = member(*root, "written_utc_ns");
        const std::optional<std::int64_t> written_ns = written ? exact_int64(*written) : std::nullopt;
        const JsonValue* list = member(*root, "instruments");
        if (!written_ns || *written_ns <= 0 || list == nullptr || list->kind != JsonValue::Kind::ARRAY) {
            return std::nullopt;
        }
        RecorderSnapshot out;
        out.written_utc_ns = *written_ns;
        for (const JsonValue& row : list->items) {
            const JsonValue* id = member(row, "security_id");
            const JsonValue* segment = member(row, "exchange_segment");
            const JsonValue* ltp = member(row, "ltp");
            const JsonValue* at = member(row, "receive_ts_utc_ns");
            const std::optional<std::int64_t> id_v = id ? exact_int64(*id) : std::nullopt;
            const std::optional<std::int64_t> seg_v = segment ? exact_int64(*segment) : std::nullopt;
            const std::optional<double> ltp_v =
                ltp && ltp->kind == JsonValue::Kind::NUMBER ? number_of(*ltp) : std::nullopt;
            const std::optional<std::int64_t> at_v = at ? exact_int64(*at) : std::nullopt;
            // A malformed row is skipped; the rest of the snapshot stays usable.
            if (!id_v || *id_v <= 0 || !seg_v || *seg_v < 0 || *seg_v > 255 || !ltp_v || *ltp_v <= 0.0 ||
                !at_v || *at_v <= 0) {
                continue;
            }
            out.prices[{static_cast<std::uint8_t>(*seg_v), *id_v}] = RecorderPrice{*ltp_v, *at_v};
        }
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

std::string_view to_string(SpotStatus v) noexcept
{
    switch (v) {
    case SpotStatus::FRESH:
        return "FRESH";
    case SpotStatus::UNAVAILABLE:
        return "UNAVAILABLE";
    case SpotStatus::NOT_RUNNING:
        return "NOT_RUNNING";
    case SpotStatus::STALE_FILE:
        return "STALE_FILE";
    case SpotStatus::STALE_PRICE:
        return "STALE_PRICE";
    }
    return "INVALID";
}

SpotStatus classify_spot(const std::optional<SpotReading>& reading,
                         std::optional<std::chrono::seconds> file_age, std::int64_t now_utc_ns,
                         std::chrono::seconds max_age) noexcept
{
    if (!reading || !file_age) {
        return SpotStatus::UNAVAILABLE;
    }
    if (!reading->running) {
        return SpotStatus::NOT_RUNNING;
    }
    if (*file_age > max_age || *file_age < std::chrono::seconds{-5}) {
        return SpotStatus::STALE_FILE;
    }
    if (reading->ltp_utc_ns) {
        const std::int64_t age_ns = now_utc_ns - *reading->ltp_utc_ns;
        const std::int64_t max_ns = static_cast<std::int64_t>(max_age.count()) * 1000000000LL;
        // A price stamped more than 5 s in the future is not trusted either.
        if (age_ns > max_ns || age_ns < -5000000000LL) {
            return SpotStatus::STALE_PRICE;
        }
    }
    return SpotStatus::FRESH;
}

// ---------------------------------------------------------------------------
// Analytics
// ---------------------------------------------------------------------------

double delta_normal_var(double net_delta, double spot, double vol, double z) noexcept
{
    return z * std::fabs(net_delta) * spot * vol / std::sqrt(risk_trading_days);
}

StressGrid stress_grid(std::span<const PositionInput> inputs, std::span<const PositionRisk> risk,
                       double spot, const RiskParameters& p) noexcept
{
    StressGrid grid{};
    const std::size_t n = std::min(inputs.size(), risk.size());
    for (std::size_t v = 0; v < risk_vol_shocks.size(); ++v) {
        for (std::size_t s = 0; s < risk_spot_shocks.size(); ++s) {
            double pnl = 0.0;
            for (std::size_t i = 0; i < n; ++i) {
                const PositionInput& in = inputs[i];
                const PositionRisk& r = risk[i];
                if (!in.contract || !r.unit || !r.years || in.position.net_qty == 0) {
                    continue;
                }
                const OptionInputs shocked{spot * (1.0 + risk_spot_shocks[s]),
                                           static_cast<double>(in.contract->key.strike_paise) / 100.0,
                                           *r.years, p.rate, r.iv.value_or(p.vol) * (1.0 + risk_vol_shocks[v]),
                                           in.contract->key.type};
                const std::optional<OptionGreeks> g = black_scholes(shocked);
                if (!g) {
                    continue;
                }
                pnl += static_cast<double>(in.position.net_qty) * (g->price - r.unit->price);
            }
            grid[v][s] = pnl;
        }
    }
    return grid;
}

std::optional<double> PositionPnl::total() const noexcept
{
    if (!realized && !unrealized) {
        return std::nullopt;
    }
    return realized.value_or(0.0) + unrealized.value_or(0.0);
}

std::string_view to_string(PnlSource v) noexcept
{
    switch (v) {
    case PnlSource::MARKET:
        return "MARKET";
    case PnlSource::BROKER:
        return "BROKER";
    case PnlSource::MODEL:
        return "MODEL";
    }
    return "INVALID";
}

PositionPnl position_pnl(const RiskPosition& p, std::optional<double> model_price,
                         std::optional<double> market_price) noexcept
{
    PositionPnl out;
    const auto qty = static_cast<double>(p.net_qty);
    if (p.net_qty < 0) {
        out.entry = p.sell_avg ? p.sell_avg : p.net_avg;
    } else if (p.net_qty > 0) {
        out.entry = p.buy_avg ? p.buy_avg : p.net_avg;
    }

    if (p.buy_qty && p.sell_qty && p.buy_avg && p.sell_avg) {
        const auto matched = static_cast<double>(std::min(*p.buy_qty, *p.sell_qty));
        out.realized_fills = matched > 0.0 ? matched * (*p.sell_avg - *p.buy_avg) : 0.0;
    }
    if (p.realized && *p.realized != 0.0) {
        // The broker's own figure (as on its terminal).
        out.realized = p.realized;
        out.realized_from_broker = true;
    } else if (out.realized_fills) {
        out.realized = out.realized_fills;
    } else {
        out.realized = p.realized;
    }

    if (p.net_qty == 0) {
        // Flat: nothing is unrealized.
        out.unrealized = 0.0;
    } else if (market_price && out.entry) {
        out.unrealized = (*market_price - *out.entry) * qty;
        out.source = PnlSource::MARKET;
        out.implied_ltp = market_price;
    } else if (p.unrealized && *p.unrealized != 0.0) {
        out.unrealized = p.unrealized;
        out.source = PnlSource::BROKER;
        if (out.entry) {
            out.implied_ltp = *out.entry + *p.unrealized / qty;
        }
    } else if (model_price && out.entry) {
        out.unrealized = (*model_price - *out.entry) * qty;
        out.source = PnlSource::MODEL;
        out.unrealized_estimated = true;
    } else {
        out.unrealized = p.unrealized;  // A 0 from the venue, or nothing.
    }
    return out;
}

MarginEstimate estimate_margin(std::span<const PositionInput> inputs, std::span<const PositionRisk> risk,
                               double spot, const RiskParameters& p) noexcept
{
    MarginEstimate out;
    const std::size_t n = std::min(inputs.size(), risk.size());
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const RiskPosition& pos = inputs[i].position;
        if (pos.net_qty < 0) {
            out.short_qty += -pos.net_qty;
        }
        if (pos.net_qty != 0 && (i >= n || !inputs[i].contract || !risk[i].unit || !risk[i].years)) {
            ++out.unmodelled;
        }
    }
    if (!std::isfinite(spot) || spot <= 0.0) {
        return out;
    }
    struct Scenario {
        double move;    // Fraction of price_scan.
        double vol;     // Absolute IV shift, fraction of vol_scan.
        double weight;
    };
    static constexpr std::array<Scenario, 16> scenarios{{
        {0.0, 1.0, 1.0}, {0.0, -1.0, 1.0},
        {1.0 / 3.0, 1.0, 1.0}, {1.0 / 3.0, -1.0, 1.0}, {-1.0 / 3.0, 1.0, 1.0}, {-1.0 / 3.0, -1.0, 1.0},
        {2.0 / 3.0, 1.0, 1.0}, {2.0 / 3.0, -1.0, 1.0}, {-2.0 / 3.0, 1.0, 1.0}, {-2.0 / 3.0, -1.0, 1.0},
        {1.0, 1.0, 1.0}, {1.0, -1.0, 1.0}, {-1.0, 1.0, 1.0}, {-1.0, -1.0, 1.0},
        {2.0, 0.0, 0.35}, {-2.0, 0.0, 0.35},
    }};
    double worst = 0.0;
    for (const Scenario& sc : scenarios) {
        const double shocked_spot = spot * (1.0 + sc.move * p.margin.price_scan);
        double pnl = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            const PositionInput& in = inputs[i];
            const PositionRisk& r = risk[i];
            if (in.position.net_qty == 0 || !in.contract || !r.unit || !r.years) {
                continue;
            }
            const double shocked_vol = std::max(0.01, r.iv.value_or(p.vol) + sc.vol * p.margin.vol_scan);
            const std::optional<OptionGreeks> g = black_scholes(OptionInputs{
                shocked_spot, static_cast<double>(in.contract->key.strike_paise) / 100.0, *r.years, p.rate,
                shocked_vol, in.contract->key.type});
            if (g) {
                pnl += static_cast<double>(in.position.net_qty) * (g->price - r.unit->price);
            }
        }
        worst = std::max(worst, -pnl * sc.weight);
    }
    const double short_notional = spot * static_cast<double>(out.short_qty);
    out.scan_risk = worst;
    out.short_option_minimum = p.margin.short_option_min * short_notional;
    out.span = std::max(out.scan_risk, out.short_option_minimum);
    out.exposure = p.margin.exposure * short_notional;
    out.total = out.span + out.exposure;
    return out;
}

PnlTotals pnl_totals(std::span<const PositionInput> inputs, const std::optional<PortfolioRisk>& risk) noexcept
{
    PnlTotals out;
    const bool have_risk = risk && risk->positions.size() == inputs.size();
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const PositionInput& in = inputs[i];
        const PositionPnl pnl = have_risk ? risk->positions[i].pnl : position_pnl(in.position, std::nullopt, in.ltp);
        ++(in.position.net_qty != 0 ? out.open_positions : out.closed_positions);
        out.realized += pnl.realized.value_or(0.0);
        out.unrealized += pnl.unrealized.value_or(0.0);
        out.unrealized_estimated = out.unrealized_estimated || pnl.unrealized_estimated;
        out.any_realized_from_broker = out.any_realized_from_broker || pnl.realized_from_broker;
    }
    return out;
}

PortfolioRisk compute_portfolio_risk(std::span<const PositionInput> inputs, double spot,
                                     std::int64_t now_utc_seconds, const RiskParameters& p) noexcept
{
    PortfolioRisk out;
    try {
        out.positions.resize(inputs.size());
    } catch (...) {
        out.unresolved = inputs.size();
        return out;
    }
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const RiskPosition& pos = inputs[i].position;
        PositionRisk& r = out.positions[i];
        const auto qty = static_cast<double>(pos.net_qty);
        ++(pos.net_qty != 0 ? out.open_positions : out.closed_positions);
        if (inputs[i].contract) {
            const MappedInstrument& c = *inputs[i].contract;
            if (c.lot_size != 0 && pos.net_qty % static_cast<std::int64_t>(c.lot_size) != 0) {
                ++out.lot_mismatch;
            }
            r.years = years_to_expiry(now_utc_seconds, c.key.expiry_date);
            if (r.years) {
                const double strike = static_cast<double>(c.key.strike_paise) / 100.0;
                // Each leg at its OWN implied vol from the live price (a single assumed IV
                // mis-sizes gamma/theta and gives far hedges no Greeks); the assumed IV only
                // without a usable price.
                r.iv = p.vol;
                if (inputs[i].ltp) {
                    if (const std::optional<double> iv = implied_vol(
                            *inputs[i].ltp, OptionInputs{spot, strike, *r.years, p.rate, p.vol, c.key.type})) {
                        r.iv = iv;
                        r.iv_from_market = true;
                    }
                }
                if (pos.net_qty != 0) {
                    ++(r.iv_from_market ? out.iv_market_legs : out.iv_assumed_legs);
                    const std::int64_t lot = c.lot_size > 0 ? static_cast<std::int64_t>(c.lot_size) : 1;
                    const bool call = c.key.type == OptionType::CALL;
                    ++(call ? out.call_legs : out.put_legs);
                    std::int64_t& lots = pos.net_qty < 0 ? (call ? out.call_lots_short : out.put_lots_short)
                                                         : (call ? out.call_lots_long : out.put_lots_long);
                    lots += (pos.net_qty < 0 ? -pos.net_qty : pos.net_qty) / lot;
                }
                r.unit = black_scholes(OptionInputs{spot, strike, *r.years, p.rate, *r.iv, c.key.type});
                // Expiring within a day: the instantaneous rate scaled to a whole
                // day overstates the decay (it can exceed the premium). Theta is
                // then the time value still to decay by expiry, at the live price
                // when there is one (else the model price).
                if (r.unit && *r.years < 1.0 / risk_days_per_year) {
                    const double intrinsic = c.key.type == OptionType::CALL ? std::max(spot - strike, 0.0)
                                                                           : std::max(strike - spot, 0.0);
                    const double price = inputs[i].ltp ? *inputs[i].ltp : r.unit->price;
                    r.unit->theta_per_day = -std::max(price - intrinsic, 0.0);
                }
            }
        }
        r.pnl = position_pnl(pos, r.unit ? std::optional<double>{r.unit->price} : std::nullopt,
                             inputs[i].ltp);
        r.implied_ltp = r.pnl.implied_ltp;
        if (r.pnl.realized) {
            out.realized_total += *r.pnl.realized;
        }
        if (r.pnl.unrealized) {
            out.unrealized_total += *r.pnl.unrealized;
            out.unrealized_estimated = out.unrealized_estimated || r.pnl.unrealized_estimated;
        }
        if (!r.unit) {
            if (pos.net_qty != 0) {
                ++out.unresolved;
            }
            continue;
        }
        r.delta = qty * r.unit->delta;
        r.gamma = qty * r.unit->gamma;
        r.theta_per_day = qty * r.unit->theta_per_day;
        r.vega_per_pct = qty * r.unit->vega_per_pct;
        out.net_delta += r.delta;
        out.net_gamma += r.gamma;
        out.net_theta_per_day += r.theta_per_day;
        out.net_vega_per_pct += r.vega_per_pct;
    }
    out.var95 = delta_normal_var(out.net_delta, spot, p.vol, risk_z95);
    out.var99 = delta_normal_var(out.net_delta, spot, p.vol, risk_z99);
    out.stress = stress_grid(inputs, out.positions, spot, p);
    double worst = 0.0;
    for (const auto& row : out.stress) {
        for (const double pnl : row) {
            worst = std::min(worst, pnl);
        }
    }
    out.worst_case_loss = -worst;
    out.margin = estimate_margin(inputs, out.positions, spot, p);
    return out;
}

std::string_view to_string(MarginStatus v) noexcept
{
    switch (v) {
    case MarginStatus::NORMAL:
        return "NORMAL";
    case MarginStatus::WARNING:
        return "WARNING";
    case MarginStatus::CRITICAL:
        return "CRITICAL";
    case MarginStatus::UNKNOWN:
        return "UNKNOWN";
    }
    return "INVALID";
}

MarginStatus classify_margin_pct(double pct) noexcept
{
    if (!std::isfinite(pct)) {
        return MarginStatus::UNKNOWN;
    }
    if (pct < 70.0) {
        return MarginStatus::NORMAL;
    }
    if (pct <= 85.0) {
        return MarginStatus::WARNING;
    }
    return MarginStatus::CRITICAL;
}

MarginUtilization margin_utilization(const MarginSnapshot& m) noexcept
{
    MarginUtilization u;
    const double total = m.available + m.utilized;
    if (!std::isfinite(total) || total <= 0.0 || m.utilized < 0.0) {
        return u;
    }
    u.total = total;
    u.pct = m.utilized / total * 100.0;
    u.status = classify_margin_pct(*u.pct);
    return u;
}

MarginUtilization margin_utilization(double used, double capital) noexcept
{
    MarginUtilization u;
    if (!std::isfinite(capital) || capital <= 0.0 || !std::isfinite(used) || used < 0.0) {
        return u;
    }
    u.total = capital;
    u.pct = used / capital * 100.0;
    u.status = classify_margin_pct(*u.pct);
    return u;
}

// ---------------------------------------------------------------------------
// Fetching
// ---------------------------------------------------------------------------

std::string_view to_string(RiskFetchErrorKind v) noexcept
{
    switch (v) {
    case RiskFetchErrorKind::REQUEST_COMPOSITION_FAILED:
        return "REQUEST_COMPOSITION_FAILED";
    case RiskFetchErrorKind::TRANSPORT_NOT_SENT:
        return "TRANSPORT_NOT_SENT";
    case RiskFetchErrorKind::TRANSPORT_OUTCOME_UNKNOWN:
        return "TRANSPORT_OUTCOME_UNKNOWN";
    case RiskFetchErrorKind::HTTP_STATUS_UNEXPECTED:
        return "HTTP_STATUS_UNEXPECTED";
    case RiskFetchErrorKind::BODY_INVALID:
        return "BODY_INVALID";
    case RiskFetchErrorKind::OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    }
    return "INVALID";
}

RiskFetchResult<Credential> RiskDashboard::login(const RiskPlan& plan, HttpTransportPort& rest,
                                                 const DrillRestCredentials& credentials,
                                                 DrillClock& clock) noexcept
{
    RiskFetchResult<Credential> out{
        RiskFetchError{RiskFetchErrorKind::REQUEST_COMPOSITION_FAILED, {}, {}}, milliseconds{0}};
    HttpRequest request{{}, HttpMethod::POST, {}, {}, {}};
    try {
        std::optional<SecretString> body =
            HandshakeDrill::compose_session_body(plan.session_vocabulary, credentials);
        if (!body) {
            return out;
        }
        request.operation = std::string{risk_operation_session};
        request.target = plan.session_target;
        request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
        request.body.reserve(body->view().size());
        request.body.append(body->view());

        const auto start = clock.now();
        HttpResult result = rest.send(request);
        out.latency = elapsed_ms(start, clock.now());
        secure_wipe(request.body);

        if (!result.has_response()) {
            out.value = transport_error(result);
            return out;
        }
        const std::uint16_t status = result.response().status;
        if (status != http_ok) {
            wipe_response(result);
            out.value = RiskFetchError{RiskFetchErrorKind::HTTP_STATUS_UNEXPECTED, status, {}};
            return out;
        }
        auto taken =
            json_take_credential(result.response().body, plan.session_vocabulary.token_path);
        wipe_response(result);
        if (const auto* e = std::get_if<JsonPathError>(&taken)) {
            RiskParseErrorKind kind = RiskParseErrorKind::MALFORMED;
            switch (*e) {
            case JsonPathError::MALFORMED:
                kind = RiskParseErrorKind::MALFORMED;
                break;
            case JsonPathError::TOO_DEEP:
                kind = RiskParseErrorKind::TOO_DEEP;
                break;
            case JsonPathError::TOO_LARGE:
                kind = RiskParseErrorKind::TOO_LARGE;
                break;
            case JsonPathError::NOT_FOUND:
                kind = RiskParseErrorKind::NOT_FOUND;
                break;
            case JsonPathError::WRONG_TYPE:
                kind = RiskParseErrorKind::WRONG_TYPE;
                break;
            case JsonPathError::VALUE_INVALID:
                kind = RiskParseErrorKind::VALUE_INVALID;
                break;
            case JsonPathError::OUT_OF_MEMORY:
                kind = RiskParseErrorKind::OUT_OF_MEMORY;
                break;
            }
            out.value = RiskFetchError{RiskFetchErrorKind::BODY_INVALID, status,
                                       RiskParseError{kind, {}}};
            return out;
        }
        out.value = std::get<Credential>(std::move(taken));
        return out;
    } catch (...) {
        secure_wipe(request.body);
        out.value = RiskFetchError{RiskFetchErrorKind::OUT_OF_MEMORY, {}, {}};
        return out;
    }
}

template <typename T, typename Read>
RiskFetchResult<T> RiskDashboard::get(std::string_view operation, const std::string& target,
                                      const RiskPlan& plan, HttpTransportPort& rest,
                                      const Credential& token, DrillClock& clock, Read read) noexcept
{
    RiskFetchResult<T> out{RiskFetchError{RiskFetchErrorKind::OUT_OF_MEMORY, {}, {}},
                           milliseconds{0}};
    // Only GET is ever composed here: the dashboard has no write request.
    HttpRequest request{{}, HttpMethod::GET, {}, {}, {}};
    const auto wipe_token = [&request] {
        for (HttpHeader& header : request.headers) {
            secure_wipe(header.value);
        }
    };
    try {
        request.operation = std::string{operation};
        request.target = target;
        HttpHeader& header = request.headers.emplace_back();
        header.name = plan.session_vocabulary.auth_header;
        const std::string_view value = CredentialAccess::view(token);
        header.value.reserve(value.size());
        header.value.append(value);

        const auto start = clock.now();
        HttpResult result = rest.send(request);
        out.latency = elapsed_ms(start, clock.now());
        wipe_token();

        if (!result.has_response()) {
            out.value = transport_error(result);
            return out;
        }
        const std::uint16_t status = result.response().status;
        if (status != http_ok) {
            wipe_response(result);
            out.value = RiskFetchError{RiskFetchErrorKind::HTTP_STATUS_UNEXPECTED, status, {}};
            return out;
        }
        auto parsed = read(result.response().body);
        wipe_response(result);
        if (const auto* e = std::get_if<RiskParseError>(&parsed)) {
            out.value = RiskFetchError{RiskFetchErrorKind::BODY_INVALID, status, *e};
            return out;
        }
        out.value = std::get<T>(std::move(parsed));
        return out;
    } catch (...) {
        wipe_token();
        out.value = RiskFetchError{RiskFetchErrorKind::OUT_OF_MEMORY, {}, {}};
        return out;
    }
}

RiskFetchResult<std::vector<RiskPosition>>
RiskDashboard::fetch_positions(const RiskPlan& plan, HttpTransportPort& rest,
                               const Credential& token, DrillClock& clock) noexcept
{
    return get<std::vector<RiskPosition>>(
        risk_operation_positions, plan.positions_target, plan, rest, token, clock,
        [&plan](std::string_view body) { return parse_risk_positions(body, plan.vocabulary); });
}

RiskFetchResult<MarginSnapshot> RiskDashboard::fetch_margin(const RiskPlan& plan,
                                                            HttpTransportPort& rest,
                                                            const Credential& token,
                                                            DrillClock& clock) noexcept
{
    return get<MarginSnapshot>(
        risk_operation_balance, plan.balance_target, plan, rest, token, clock,
        [&plan](std::string_view body) { return parse_risk_margin(body, plan.vocabulary); });
}

RiskFetchResult<std::vector<std::string>>
RiskDashboard::fetch_field_list(const RiskPlan& plan, HttpTransportPort& rest, const Credential& token,
                                DrillClock& clock, bool balance) noexcept
{
    return get<std::vector<std::string>>(
        balance ? risk_operation_balance : risk_operation_positions,
        balance ? plan.balance_target : plan.positions_target, plan, rest, token, clock,
        [](std::string_view body) { return list_json_fields(body); });
}

std::optional<std::string>
compose_risk_target(const RestConfig& config, std::string_view base, std::string_view path,
                    std::span<const std::pair<std::string, std::string>> static_params,
                    const std::optional<std::string>& client_id_param,
                    const std::optional<std::string>& client_id)
{
    if (client_id.has_value() != client_id_param.has_value() ||
        (client_id && !is_valid_client_id(*client_id))) {
        return std::nullopt;
    }
    std::string target{base};
    target.append(path);
    for (const auto& [name, value] : static_params) {
        append_query_parameter(target, name, value);
    }
    if (client_id) {
        append_query_parameter(target, *client_id_param, *client_id);
    }
    const EndpointResult parsed = parse_endpoint(target, Scheme::HTTPS);
    const auto* endpoint = std::get_if<Endpoint>(&parsed);
    if (endpoint == nullptr || !same_origin(*endpoint, config.base) ||
        !endpoint->path_and_query.starts_with(config.base.path_and_query)) {
        return std::nullopt;
    }
    return target;
}

// ---------------------------------------------------------------------------
// Console frame
// ---------------------------------------------------------------------------

namespace {

constexpr std::string_view ansi_reset = "\x1b[0m";
constexpr std::string_view ansi_bold = "\x1b[1m";
constexpr std::string_view ansi_green = "\x1b[32m";
constexpr std::string_view ansi_yellow = "\x1b[33m";
constexpr std::string_view ansi_red = "\x1b[31m";
constexpr std::string_view ansi_dim = "\x1b[2m";
constexpr std::string_view ansi_clear = "\x1b[2J\x1b[H";

enum class Tone : std::uint8_t { PLAIN, GOOD, WARN, BAD, DIM };

class Frame {
  public:
    explicit Frame(bool ansi) : ansi_{ansi} {}

    void text(std::string_view s) { out_.append(s); }
    void line(std::string_view s = {})
    {
        out_.append(s);
        out_.push_back('\n');
    }
    void tone(Tone t, std::string_view s)
    {
        if (!ansi_ || t == Tone::PLAIN) {
            out_.append(s);
            return;
        }
        switch (t) {
        case Tone::GOOD:
            out_.append(ansi_green);
            break;
        case Tone::WARN:
            out_.append(ansi_yellow);
            break;
        case Tone::BAD:
            out_.append(ansi_red);
            break;
        case Tone::DIM:
            out_.append(ansi_dim);
            break;
        case Tone::PLAIN:
            break;
        }
        out_.append(s);
        out_.append(ansi_reset);
    }
    void bold(std::string_view s)
    {
        if (ansi_) {
            out_.append(ansi_bold);
        }
        out_.append(s);
        if (ansi_) {
            out_.append(ansi_reset);
        }
    }
    [[nodiscard]] bool ansi() const noexcept { return ansi_; }
    std::string take() { return std::move(out_); }

  private:
    bool ansi_;
    std::string out_;
};

std::string fixed(double value, int precision)
{
    if (!std::isfinite(value)) {
        return "n/a";
    }
    char text[64] = {};
    std::snprintf(text, sizeof text, "%.*f", precision, value);
    return std::string{text};
}

std::string fixed(const std::optional<double>& value, int precision)
{
    return value ? fixed(*value, precision) : std::string{"-"};
}

std::string signed_fixed(double value, int precision)
{
    if (!std::isfinite(value)) {
        return "n/a";
    }
    char text[64] = {};
    std::snprintf(text, sizeof text, "%+.*f", precision, value);
    return std::string{text};
}

// Right- or left-aligned in `width` columns (ASCII only).
std::string pad(std::string_view s, std::size_t width, bool right)
{
    std::string out;
    if (s.size() >= width) {
        out.assign(s.substr(0, width));
        return out;
    }
    if (right) {
        out.append(width - s.size(), ' ');
        out.append(s);
    } else {
        out.append(s);
        out.append(width - s.size(), ' ');
    }
    return out;
}

// Venue text is shown only as printable ASCII, so a payload cannot inject a
// terminal control sequence.
std::string printable(std::string_view s, std::size_t max)
{
    std::string out;
    for (const char c : s) {
        if (out.size() >= max) {
            break;
        }
        out.push_back(c >= ' ' && c <= '~' ? c : '?');
    }
    return out;
}

Tone spot_tone(SpotStatus s) noexcept
{
    return s == SpotStatus::FRESH ? Tone::GOOD : Tone::BAD;
}

Tone margin_tone(MarginStatus s) noexcept
{
    switch (s) {
    case MarginStatus::NORMAL:
        return Tone::GOOD;
    case MarginStatus::WARNING:
        return Tone::WARN;
    case MarginStatus::CRITICAL:
    case MarginStatus::UNKNOWN:
        return Tone::BAD;
    }
    return Tone::BAD;
}

void fetch_status(Frame& f, std::string_view name, const RiskFetchStatus& s,
                  std::int64_t now_utc_seconds)
{
    f.text(name);
    f.text(": ");
    if (s.ok) {
        f.tone(Tone::GOOD, "OK");
    } else if (s.error) {
        std::string e = "ERROR ";
        e.append(to_string(s.error->kind));
        if (s.error->parse) {
            e.push_back('/');
            e.append(to_string(s.error->parse->kind));
            if (s.error->parse->row) {
                e.append(" row=");
                e.append(std::to_string(*s.error->parse->row + 1));
            }
        }
        f.tone(Tone::BAD, e);
    } else {
        f.tone(Tone::DIM, "PENDING");
    }
    if (s.http_status) {
        f.text(" http=");
        f.text(std::to_string(*s.http_status));
    }
    f.text(" ");
    f.text(std::to_string(s.latency.count()));
    f.text(" ms");
    if (s.data_utc_seconds) {
        const std::int64_t age = std::max<std::int64_t>(0, now_utc_seconds - *s.data_utc_seconds);
        f.text(" data age ");
        f.tone(s.ok ? Tone::PLAIN : Tone::WARN, std::to_string(age) + " s" + (s.ok ? "" : " STALE"));
    }
}

}  // namespace

namespace {

// The open positions' margin: 0 for a flat book (no spot needed), else the
// estimate made with the analytics; nullopt without them.
std::optional<MarginEstimate> open_position_margin(const DashboardView& view)
{
    const bool flat = std::none_of(view.inputs.begin(), view.inputs.end(),
                                   [](const PositionInput& in) { return in.position.net_qty != 0; });
    if (view.positions_status.data_utc_seconds && flat) {
        return MarginEstimate{};
    }
    if (view.risk) {
        return view.risk->margin;
    }
    return std::nullopt;
}

}  // namespace

std::string render_dashboard(const DashboardView& view)
{
    Frame f{view.ansi};
    if (f.ansi()) {
        f.text(ansi_clear);
    }

    // Header.
    f.bold("LIVE RISK SURVEILLANCE (read-only, no order capability)");
    f.text("   ");
    f.text(format_ist(view.now_utc_seconds));
    f.text("   refresh #");
    f.line(std::to_string(view.refresh));

    const MarketStatus market = market_status(view.now_utc_seconds);
    f.text("Market: ");
    f.tone(market == MarketStatus::OPEN ? Tone::GOOD : Tone::WARN, to_string(market));
    f.text("   NIFTY spot: ");
    f.text(fixed(view.spot, 2));
    f.text(" [");
    f.tone(spot_tone(view.spot_status), to_string(view.spot_status));
    f.text("]   ATM: ");
    const std::optional<double> atm =
        view.spot ? atm_strike(*view.spot, view.strike_step) : std::nullopt;
    f.text(fixed(atm, 0));
    f.text("   IV (assumed): ");
    f.text(fixed(view.parameters.vol * 100.0, 2));
    f.text("%   r: ");
    f.text(fixed(view.parameters.rate * 100.0, 2));
    f.line("%");

    fetch_status(f, "Positions", view.positions_status, view.now_utc_seconds);
    f.text("   ");
    fetch_status(f, "Balance", view.margin_status, view.now_utc_seconds);
    f.line();
    if (view.feed && view.feed->recorder) {
        f.text("Live prices (Dhan recorder): ");
        f.tone(view.feed->connected ? Tone::GOOD : Tone::BAD, view.feed->connected ? "LIVE" : "STALE/NO FILE");
        f.line(" " + std::to_string(view.feed->priced) + "/" + std::to_string(view.feed->subscribed) +
               " open positions priced" +
               (view.feed->snapshot_age ? ", snapshot age " + std::to_string(view.feed->snapshot_age->count()) + " s"
                                        : std::string{}));
    } else if (view.feed) {
        f.text("Live prices: ");
        f.tone(view.feed->connected ? Tone::GOOD : Tone::BAD, view.feed->connected ? "CONNECTED" : "DOWN");
        std::string line = " " + std::to_string(view.feed->priced) + "/" + std::to_string(view.feed->subscribed) +
                           " open positions priced, disconnects " + std::to_string(view.feed->disconnects);
        if (view.feed->last_reason) {
            line += ", venue reason " + std::to_string(*view.feed->last_reason) + " (" +
                    std::string{feed_disconnect_meaning(*view.feed->last_reason)} + ")";
        }
        if (view.feed->halted) {
            line += " - STOPPED retrying";
        }
        f.line(line);
    } else {
        f.tone(Tone::WARN, "Live prices: OFF (no --ltp-file); P&L uses the broker figure or the model");
        f.line();
    }
    f.line();

    // Open positions table (net quantity not 0); closed ones are summarized
    // below it.
    f.bold(
        "| Symbol                 |   Strike | Type | Expiry     |  Net Qty |      Entry |"
        "       LTP |    Model | P&L (Unreal) |     Delta |     Gamma |  Theta/day |       Vega |");
    f.line();
    const bool have_risk = view.risk && view.risk->positions.size() == view.inputs.size();
    std::size_t open_rows = 0;
    std::size_t closed_rows = 0;
    double closed_realized = 0.0;
    for (std::size_t i = 0; i < view.inputs.size(); ++i) {
        const PositionInput& in = view.inputs[i];
        const RiskPosition& p = in.position;
        const PositionRisk* r = have_risk ? &view.risk->positions[i] : nullptr;
        const PositionPnl pnl = r != nullptr ? r->pnl : position_pnl(p, std::nullopt, in.ltp);
        if (p.net_qty == 0) {
            ++closed_rows;
            closed_realized += pnl.realized.value_or(0.0);
            continue;
        }
        ++open_rows;
        std::string row = "| ";
        row += pad(printable(p.symbol, 22), 22, false);
        row += " | ";
        if (in.contract) {
            row += pad(fixed(static_cast<double>(in.contract->key.strike_paise) / 100.0, 2), 8, true);
            row += " | ";
            row += pad(in.contract->key.type == OptionType::CALL ? "CE" : "PE", 4, false);
            row += " | ";
            row += pad(in.contract->key.expiry_date, 10, false);
        } else {
            row += pad("-", 8, true);
            row += " | ";
            row += pad("-", 4, false);
            row += " | ";
            row += pad("UNRESOLVED", 10, false);
        }
        row += " | ";
        row += pad(std::to_string(p.net_qty), 8, true);
        row += " | ";
        row += pad(fixed(pnl.entry, 2), 10, true);
        row += " | ";
        row += pad(fixed(pnl.implied_ltp, 2), 9, true);
        row += " | ";
        row += pad(r && r->unit ? fixed(r->unit->price, 2) : std::string{"-"}, 8, true);
        row += " | ";
        row += pad(pnl.unrealized ? signed_fixed(*pnl.unrealized, 2) + (pnl.unrealized_estimated ? "~" : "")
                                  : std::string{"-"},
                   12, true);
        row += " | ";
        const bool g = r != nullptr && r->unit.has_value();
        row += pad(g ? signed_fixed(r->delta, 2) : std::string{"-"}, 9, true);
        row += " | ";
        row += pad(g ? signed_fixed(r->gamma, 4) : std::string{"-"}, 9, true);
        row += " | ";
        row += pad(g ? signed_fixed(r->theta_per_day, 2) : std::string{"-"}, 10, true);
        row += " | ";
        row += pad(g ? signed_fixed(r->vega_per_pct, 2) : std::string{"-"}, 10, true);
        row += " |";
        f.line(row);
    }
    if (open_rows == 0) {
        // A book never fetched is not a flat book.
        if (view.positions_status.data_utc_seconds) {
            f.tone(Tone::DIM, "  (no open positions)");
        } else {
            f.tone(Tone::BAD, "  (no positions data yet)");
        }
        f.line();
    }
    if (closed_rows != 0) {
        f.line("  Closed today (net qty 0, no margin): " + std::to_string(closed_rows) +
               " position(s), realized P&L Rs " + signed_fixed(closed_realized, 2));
    }
    f.tone(Tone::DIM,
           "  Greeks are per position (net qty x per unit). Entry = sell avg (short) or buy avg "
           "(long). LTP = last traded price from the feed (or entry + broker unrealized/qty); "
           "Model = Black-Scholes at the assumed IV; ~ = P&L estimated at the model price.");
    f.line();
    f.line();

    // P&L (with or without a fresh spot).
    const PnlTotals totals = pnl_totals(view.inputs, view.risk);
    f.line("Total P&L: Rs " + signed_fixed(totals.total(), 2) + "   Realized: Rs " +
           signed_fixed(totals.realized, 2) + (totals.any_realized_from_broker ? " (broker)" : " (fills)") +
           "   Unrealized: Rs " + signed_fixed(totals.unrealized, 2) +
           (totals.unrealized_estimated ? " (est. at model IV)" : ""));
    f.line();

    // Portfolio aggregates.
    f.bold("Portfolio Greeks");
    f.line();
    if (view.risk) {
        const PortfolioRisk& r = *view.risk;
        f.line("  Net Delta: " + signed_fixed(r.net_delta, 2) +
               "   Net Gamma: " + signed_fixed(r.net_gamma, 4) +
               "   Net Theta: Rs " + signed_fixed(r.net_theta_per_day, 2) + "/day" +
               "   Net Vega: Rs " + signed_fixed(r.net_vega_per_pct, 2) + " per 1% IV");
        if (!r.complete()) {
            f.tone(Tone::BAD, "  INCOMPLETE: " + std::to_string(r.unresolved) +
                                  " open position(s) not modelled (no contract resolved); "
                                  "Greeks, VaR, and stress exclude them.");
            f.line();
        }
        if (r.lot_mismatch != 0) {
            f.tone(Tone::BAD, "  CHECK UNITS: " + std::to_string(r.lot_mismatch) +
                                  " position(s) not a whole number of lots; the quantity unit "
                                  "may not be units of the underlying.");
            f.line();
        }
    } else {
        f.tone(Tone::BAD, "  Not computed: spot not FRESH or no positions data.");
        f.line();
    }
    f.line();

    // RMS and capital.
    f.bold("RMS & Capital Surveillance");
    f.line();
    const std::optional<MarginEstimate> est = open_position_margin(view);
    if (est) {
        f.text("  Margin for open positions (est.): Rs " + fixed(est->total, 2) + "   SPAN: Rs " +
               fixed(est->span, 2) + "   Exposure: Rs " + fixed(est->exposure, 2));
        if (view.margin) {
            const MarginUtilization u = margin_utilization(est->total, view.margin->available);
            f.text("   of available: " + fixed(u.pct, 2) + "% [");
            f.tone(margin_tone(u.status), to_string(u.status));
            f.text("]");
        }
        f.line();
        if (est->unmodelled != 0) {
            f.tone(Tone::BAD, "  " + std::to_string(est->unmodelled) +
                                  " open position(s) not in the margin estimate (too low).");
            f.line();
        }
    } else {
        f.tone(Tone::BAD, "  Margin for open positions: n/a (spot not FRESH)");
        f.line();
    }
    if (view.margin) {
        f.text("  Broker RMS as reported - Available: Rs " + fixed(view.margin->available, 2) + "   Utilized: Rs " +
               fixed(view.margin->utilized, 2) + "   Collateral: " +
               (view.margin->collateral ? "Rs " + fixed(*view.margin->collateral, 2)
                                        : std::string{"-"}));
        f.line();
        if (!view.margin->details.empty()) {
            std::string line = " ";
            for (const auto& [label, value] : view.margin->details) {
                line += "  " + printable(label, 40) + ": " + (value ? "Rs " + fixed(*value, 2) : std::string{"-"});
            }
            f.line(line);
        }
    } else {
        f.tone(Tone::BAD, "  No margin data.");
        f.line();
    }
    if (view.risk) {
        const PortfolioRisk& r = *view.risk;
        f.line("  1-Day VaR 95%: Rs " + fixed(r.var95, 2) + "   1-Day VaR 99%: Rs " +
               fixed(r.var99, 2) + "   Stress worst-case loss: Rs " +
               fixed(r.worst_case_loss, 2));
        f.line();
        f.bold("Stress P&L (Rs; full revaluation, same expiry time)");
        f.line();
        std::string head = "  IV \\ Spot  ";
        for (const double s : risk_spot_shocks) {
            head += pad(signed_fixed(s * 100.0, 0) + "%", 13, true);
        }
        f.line(head);
        for (std::size_t v = 0; v < risk_vol_shocks.size(); ++v) {
            std::string row = "  " + pad(signed_fixed(risk_vol_shocks[v] * 100.0, 0) + "% IV", 10, false);
            for (std::size_t s = 0; s < risk_spot_shocks.size(); ++s) {
                row += pad(signed_fixed(r.stress[v][s], 0), 13, true);
            }
            f.line(row);
        }
    }
    f.line();
    f.tone(Tone::DIM,
           "q or Ctrl+C to quit. Model figures for surveillance only. The margin is an estimate "
           "(SPAN-style scan + exposure), not the exchange's SPAN. Exchange holidays are not known.");
    f.line();
    return f.take();
}

// ---------------------------------------------------------------------------
// HTML page
// ---------------------------------------------------------------------------

namespace {

// No script and no load of any kind: only the inline style is allowed.
constexpr std::string_view html_head_start =
    "<!doctype html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
    "<meta http-equiv=\"Content-Security-Policy\" content=\"default-src 'none'; "
    "style-src 'unsafe-inline'\">\n";

constexpr std::string_view html_style = R"(<style>
:root{--bg:#0b1020;--panel:#141b2d;--panel2:#1b2440;--line:#26304d;--text:#e6ebf5;--muted:#8a94b0;
--good:#22c55e;--warn:#f59e0b;--bad:#ef4444;--accent:#38bdf8;--violet:#a78bfa}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--text);font:14px/1.45 "Segoe UI",system-ui,sans-serif}
.wrap{max-width:1500px;margin:0 auto;padding:16px}
header{display:flex;flex-wrap:wrap;align-items:center;gap:10px 18px;padding:14px 18px;
background:linear-gradient(90deg,#1e3a8a,#6d28d9);border-radius:12px}
h1{font-size:18px;margin:0;letter-spacing:.3px}
h2{font-size:13px;text-transform:uppercase;letter-spacing:1px;color:var(--muted);margin:22px 0 8px}
.meta{color:#dbe4ff;font-variant-numeric:tabular-nums}
.pill{display:inline-block;padding:2px 10px;border-radius:999px;font-weight:600;font-size:12px}
.p-good{background:rgba(34,197,94,.18);color:var(--good);border:1px solid rgba(34,197,94,.5)}
.p-warn{background:rgba(245,158,11,.18);color:var(--warn);border:1px solid rgba(245,158,11,.5)}
.p-bad{background:rgba(239,68,68,.18);color:var(--bad);border:1px solid rgba(239,68,68,.5)}
.p-dim{background:rgba(138,148,176,.15);color:var(--muted);border:1px solid var(--line)}
.banner{margin-top:12px;padding:10px 14px;border-radius:10px;font-weight:600}
.b-bad{background:rgba(239,68,68,.15);border:1px solid var(--bad);color:#fecaca}
.b-warn{background:rgba(245,158,11,.12);border:1px solid var(--warn);color:#fde68a}
.grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(170px,1fr));gap:12px}
.card{background:var(--panel);border:1px solid var(--line);border-radius:12px;padding:12px 14px;
border-top:3px solid var(--accent)}
.card .k{color:var(--muted);font-size:12px}
.card .v{font-size:22px;font-weight:700;margin-top:2px;font-variant-numeric:tabular-nums}
.card .s{color:var(--muted);font-size:12px}
.c-good{border-top-color:var(--good)}.c-warn{border-top-color:var(--warn)}.c-bad{border-top-color:var(--bad)}
.c-violet{border-top-color:var(--violet)}
.bar{height:8px;border-radius:99px;background:var(--panel2);overflow:hidden;margin-top:8px}
.bar>span{display:block;height:100%}
.status{display:flex;flex-wrap:wrap;gap:8px 20px;color:var(--muted);margin-top:12px}
table{width:100%;border-collapse:collapse;background:var(--panel);border-radius:12px;overflow:hidden}
th,td{padding:7px 10px;border-bottom:1px solid var(--line);text-align:right;white-space:nowrap;
font-variant-numeric:tabular-nums}
th{background:var(--panel2);color:var(--muted);font-weight:600;font-size:12px}
td.l,th.l{text-align:left}
tr:hover td{background:rgba(56,189,248,.06)}
.pos{color:var(--good)}.neg{color:var(--bad)}.dim{color:var(--muted)}
.scroll{overflow-x:auto;border-radius:12px;border:1px solid var(--line)}
.heat td{font-weight:600}
footer{color:var(--muted);font-size:12px;margin:22px 0 8px}
</style>
)";

void html_escape_into(std::string& out, std::string_view s)
{
    for (const char c : s) {
        switch (c) {
        case '&':
            out.append("&amp;");
            break;
        case '<':
            out.append("&lt;");
            break;
        case '>':
            out.append("&gt;");
            break;
        case '"':
            out.append("&quot;");
            break;
        case '\'':
            out.append("&#39;");
            break;
        default:
            out.push_back(c >= ' ' && c <= '~' ? c : '?');
            break;
        }
    }
}

std::string esc(std::string_view s)
{
    std::string out;
    html_escape_into(out, s);
    return out;
}

std::string_view pill_class(Tone t) noexcept
{
    switch (t) {
    case Tone::GOOD:
        return "p-good";
    case Tone::WARN:
        return "p-warn";
    case Tone::BAD:
        return "p-bad";
    case Tone::DIM:
    case Tone::PLAIN:
        return "p-dim";
    }
    return "p-dim";
}

std::string pill(Tone t, std::string_view text)
{
    std::string out = "<span class=\"pill ";
    out.append(pill_class(t));
    out.append("\">");
    html_escape_into(out, text);
    out.append("</span>");
    return out;
}

// A signed number in green (positive), red (negative), or plain.
std::string signed_cell(double v, int precision)
{
    std::string out = "<span class=\"";
    out.append(v > 0 ? "pos" : (v < 0 ? "neg" : "dim"));
    out.append("\">");
    out.append(signed_fixed(v, precision));
    out.append("</span>");
    return out;
}

void card(std::string& out, std::string_view tone_class, std::string_view key, std::string_view value,
          std::string_view sub)
{
    out.append("<div class=\"card ");
    out.append(tone_class);
    out.append("\"><div class=\"k\">");
    html_escape_into(out, key);
    out.append("</div><div class=\"v\">");
    out.append(value);  // Already escaped or markup made here.
    out.append("</div><div class=\"s\">");
    html_escape_into(out, sub);
    out.append("</div></div>\n");
}

void fetch_status_html(std::string& out, std::string_view name, const RiskFetchStatus& s,
                       std::int64_t now_utc_seconds)
{
    out.append("<span>");
    html_escape_into(out, name);
    out.append(": ");
    if (s.ok) {
        out.append(pill(Tone::GOOD, "OK"));
    } else if (s.error) {
        std::string e = "ERROR ";
        e.append(to_string(s.error->kind));
        if (s.error->parse) {
            e.push_back('/');
            e.append(to_string(s.error->parse->kind));
            if (s.error->parse->row) {
                e.append(" row ");
                e.append(std::to_string(*s.error->parse->row + 1));
            }
            if (!s.error->parse->field.empty()) {
                e.append(" field ");
                e.append(s.error->parse->field);
            }
        }
        out.append(pill(Tone::BAD, e));
    } else {
        out.append(pill(Tone::DIM, "PENDING"));
    }
    if (s.http_status) {
        out.append(" http ");
        out.append(std::to_string(*s.http_status));
    }
    out.append(" &middot; ");
    out.append(std::to_string(s.latency.count()));
    out.append(" ms");
    if (s.data_utc_seconds) {
        const std::int64_t age = std::max<std::int64_t>(0, now_utc_seconds - *s.data_utc_seconds);
        out.append(" &middot; data age ");
        out.append(std::to_string(age));
        out.append(" s");
        if (!s.ok) {
            out.append(" ");
            out.append(pill(Tone::WARN, "STALE"));
        }
    }
    out.append("</span>");
}

// "Rs 1,82,500": whole rupees with Indian digit grouping (3, then 2s).
std::string inr(double v)
{
    if (!std::isfinite(v) || std::fabs(v) >= 1e15) {
        return "n/a";
    }
    const auto whole = static_cast<long long>(std::llround(std::fabs(v)));
    const std::string digits = std::to_string(whole);
    std::string grouped;
    const std::size_t n = digits.size();
    for (std::size_t i = 0; i < n; ++i) {
        grouped.push_back(digits[i]);
        const std::size_t left = n - i - 1;
        if (left > 0 && (left == 3 || (left > 3 && (left - 3) % 2 == 0))) {
            grouped.push_back(',');
        }
    }
    return std::string{v < 0 && whole != 0 ? "-Rs " : "Rs "} + grouped;
}

// Green for a gain, red for a loss, the intensity scaled to the largest cell.
std::string heat_style(double v, double max_abs)
{
    if (!std::isfinite(v) || max_abs <= 0.0) {
        return {};
    }
    const double a = 0.12 + 0.6 * std::min(1.0, std::fabs(v) / max_abs);
    char text[96] = {};
    std::snprintf(text, sizeof text, " style=\"background:rgba(%s,%.2f)\"",
                  v >= 0 ? "34,197,94" : "239,68,68", a);
    return std::string{text};
}

}  // namespace

std::string render_dashboard_html(const DashboardView& view, std::uint32_t refresh_seconds)
{
    std::string h;
    h.reserve(32768);
    h.append(html_head_start);
    if (!view.stopped) {
        h.append("<meta http-equiv=\"refresh\" content=\"");
        h.append(std::to_string(std::clamp<std::uint32_t>(refresh_seconds, min_refresh_seconds,
                                                          max_refresh_seconds)));
        h.append("\">\n");
    }
    h.append("<title>");
    h.append(esc(view.title));
    h.append("</title>\n");
    h.append(html_style);
    h.append("</head>\n<body><div class=\"wrap\">\n");

    // Header.
    const MarketStatus market = market_status(view.now_utc_seconds);
    const std::optional<double> atm =
        view.spot ? atm_strike(*view.spot, view.strike_step) : std::nullopt;
    h.append("<header><h1>");
    h.append(esc(view.title));
    h.append("</h1>");
    // Page toggle: one segment per page; the current page has an empty href.
    if (!view.links.empty()) {
        h.append("<span style=\"display:inline-flex;border:1px solid #475569;border-radius:999px;"
                 "overflow:hidden;font-weight:600;font-size:14px\">");
        for (const auto& [label, href] : view.links) {
            if (href.empty()) {
                h.append("<span style=\"padding:6px 16px;background:#2563eb;color:#fff\">");
                h.append(esc(label));
                h.append("</span>");
            } else {
                h.append("<a href=\"");
                h.append(esc(href));
                h.append("\" style=\"padding:6px 16px;color:inherit;text-decoration:none\">");
                h.append(esc(label));
                h.append("</a>");
            }
        }
        h.append("</span>");
    }
    h.append(pill(Tone::GOOD, "READ-ONLY"));
    h.append("<span class=\"meta\">");
    h.append(esc(format_ist(view.now_utc_seconds)));
    h.append(" &middot; refresh #");
    h.append(std::to_string(view.refresh));
    h.append("</span>");
    h.append("<span class=\"meta\">Market ");
    h.append(pill(market == MarketStatus::OPEN ? Tone::GOOD : Tone::WARN, to_string(market)));
    h.append("</span><span class=\"meta\">NIFTY <b>");
    h.append(fixed(view.spot, 2));
    h.append("</b> ");
    h.append(pill(spot_tone(view.spot_status), to_string(view.spot_status)));
    h.append("</span><span class=\"meta\">ATM <b>");
    h.append(fixed(atm, 0));
    h.append("</b> &middot; IV ");
    if (view.risk && view.risk->iv_market_legs + view.risk->iv_assumed_legs > 0) {
        // 2026-11-01: per-leg market IV; the assumed IV only for legs without a usable price.
        h.append("per leg from market (" + std::to_string(view.risk->iv_market_legs) + "/" +
                 std::to_string(view.risk->iv_market_legs + view.risk->iv_assumed_legs) + " legs), else ");
    }
    h.append(fixed(view.parameters.vol * 100.0, 2));
    h.append("% &middot; r ");
    h.append(fixed(view.parameters.rate * 100.0, 2));
    h.append("%</span></header>\n");

    if (view.stopped) {
        h.append("<div class=\"banner b-bad\">Dashboard stopped at ");
        h.append(esc(format_ist(view.now_utc_seconds)));
        h.append(". This page no longer updates.</div>\n");
    }
    if (view.spot_status != SpotStatus::FRESH) {
        h.append("<div class=\"banner b-bad\">Spot is ");
        h.append(to_string(view.spot_status));
        h.append(": Greeks, VaR, and stress are not computed.</div>\n");
    }
    if (!view.positions_status.ok || !view.margin_status.ok) {
        h.append("<div class=\"banner b-warn\">A fetch failed: the data shown may be stale "
                 "(see the status line).</div>\n");
    }
    if (view.risk && !view.risk->complete()) {
        h.append("<div class=\"banner b-bad\">INCOMPLETE: ");
        h.append(std::to_string(view.risk->unresolved));
        h.append(" open position(s) not modelled (no contract resolved); Greeks, VaR, and stress "
                 "exclude them.</div>\n");
    }
    if (view.risk && view.risk->lot_mismatch != 0) {
        h.append("<div class=\"banner b-bad\">CHECK UNITS: ");
        h.append(std::to_string(view.risk->lot_mismatch));
        h.append(" position(s) not a whole number of lots.</div>\n");
    }

    h.append("<div class=\"status\">");
    fetch_status_html(h, "Positions", view.positions_status, view.now_utc_seconds);
    fetch_status_html(h, "Balance", view.margin_status, view.now_utc_seconds);
    h.append("<span>Live prices: ");
    if (view.feed && view.feed->recorder) {
        h.append(pill(view.feed->connected ? Tone::GOOD : Tone::BAD, view.feed->connected ? "LIVE" : "STALE"));
        h.append(" Dhan recorder &middot; " + std::to_string(view.feed->priced) + "/" +
                 std::to_string(view.feed->subscribed) + " open priced");
        if (view.feed->snapshot_age) {
            h.append(" &middot; snapshot " + std::to_string(view.feed->snapshot_age->count()) + " s old");
        } else {
            h.append(" &middot; no snapshot file");
        }
    } else if (view.feed) {
        h.append(pill(view.feed->connected ? Tone::GOOD : Tone::BAD, view.feed->connected ? "CONNECTED" : "DOWN"));
        h.append(" " + std::to_string(view.feed->priced) + "/" + std::to_string(view.feed->subscribed) +
                 " priced &middot; disconnects " + std::to_string(view.feed->disconnects));
        if (view.feed->last_reason) {
            h.append(" &middot; ");
            h.append(pill(Tone::BAD, "venue reason " + std::to_string(*view.feed->last_reason) + ": " +
                                         std::string{feed_disconnect_meaning(*view.feed->last_reason)}));
        }
        if (view.feed->halted) {
            h.append(" " + pill(Tone::BAD, "STOPPED retrying"));
        }
    } else {
        h.append(pill(Tone::WARN, "OFF"));
        h.append(" P&amp;L from the broker figure or the model");
    }
    h.append("</span>");
    h.append("</div>\n");

    // KPI cards: P&L (always), then the analytics (fresh spot only).
    h.append("<h2>Portfolio</h2><div class=\"grid\">\n");
    {
        const PnlTotals t = pnl_totals(view.inputs, view.risk);
        card(h, t.total() >= 0 ? "c-good" : "c-bad", "Total P&L", signed_cell(t.total(), 0),
             t.unrealized_estimated ? "Rs, realized + unrealized (est.)" : "Rs, realized + unrealized");
        card(h, t.realized >= 0 ? "c-good" : "c-bad", "Realized P&L", signed_cell(t.realized, 0),
             t.any_realized_from_broker ? "Rs, broker figure" : "Rs, from fills (sell avg - buy avg)");
        card(h, t.unrealized >= 0 ? "c-good" : "c-bad", "Unrealized P&L", signed_cell(t.unrealized, 0),
             t.open_positions == 0          ? "Rs, no open position"
             : t.unrealized_estimated       ? "Rs, est. at model IV (no live price)"
                                            : "Rs, at live (or broker) prices");
        card(h, "", "Open / closed", std::to_string(t.open_positions) + " / " + std::to_string(t.closed_positions),
             "positions (closed use no margin)");
    }
    if (view.risk) {
        const PortfolioRisk& r = *view.risk;
        // Open calls vs puts.
        card(h, "", "Calls / Puts open",
             std::to_string(r.call_legs) + " / " + std::to_string(r.put_legs),
             "legs; lots short/long: CE " + std::to_string(r.call_lots_short) + "/" +
                 std::to_string(r.call_lots_long) + ", PE " + std::to_string(r.put_lots_short) + "/" +
                 std::to_string(r.put_lots_long));
        card(h, "", "Net Delta", signed_cell(r.net_delta, 2), "units of NIFTY");
        card(h, "c-violet", "Net Gamma", signed_cell(r.net_gamma, 4), "delta per 1 point");
        card(h, r.net_theta_per_day >= 0 ? "c-good" : "c-bad", "Net Theta",
             signed_cell(r.net_theta_per_day, 0), "Rs per day; legs expiring today: time value left");
        card(h, "c-violet", "Net Vega", signed_cell(r.net_vega_per_pct, 0), "Rs per 1% IV");
        card(h, "c-warn", "1-Day VaR 95%", inr(r.var95), "delta-normal");
        card(h, "c-bad", "1-Day VaR 99%", inr(r.var99), "delta-normal");
        card(h, r.worst_case_loss > 0 ? "c-bad" : "c-good", "Stress worst case",
             inr(r.worst_case_loss), "loss across the grid");
    } else {
        card(h, "c-bad", "Greeks", "<span class=\"dim\">n/a</span>",
             "spot not FRESH or no positions data");
    }

    h.append("</div>\n");

    // Margin: the broker's RMS figures exactly as reported (the only margin
    // shown; the page makes no estimate of its own).
    h.append("<h2>Margin (broker RMS, as reported)</h2><div class=\"grid\">\n");
    if (view.margin) {
        const MarginUtilization u = margin_utilization(view.margin->utilized, view.margin->available);
        const Tone t = margin_tone(u.status);
        const std::string_view colour = t == Tone::GOOD ? "var(--good)"
                                        : t == Tone::WARN ? "var(--warn)"
                                                          : "var(--bad)";
        std::string value = fixed(u.pct, 1) + "% " + pill(t, to_string(u.status));
        if (u.pct) {
            value += "<div class=\"bar\"><span style=\"width:" +
                     fixed(std::clamp(*u.pct, 0.0, 100.0), 1) + "%;background:" +
                     std::string{colour} + "\"></span></div>";
        }
        card(h, t == Tone::GOOD ? "c-good" : (t == Tone::WARN ? "c-warn" : "c-bad"), "Margin used",
             value, "utilized of the broker's available; warn 70%, critical above 85%");
        card(h, "", "Utilized", inr(view.margin->utilized), "broker figure");
        card(h, "", "Available", inr(view.margin->available), "broker figure");
        for (const auto& [label, figure] : view.margin->details) {
            card(h, "", label, figure ? inr(*figure) : std::string{"-"}, "broker figure");
        }
        card(h, "", "Collateral",
             view.margin->collateral ? inr(*view.margin->collateral) : std::string{"-"},
             "if reported");
    } else {
        card(h, "c-bad", "Broker RMS", "<span class=\"dim\">n/a</span>", "no balance data");
    }
    h.append("</div>\n");

    // Open positions (net quantity not 0), then the closed ones.
    const bool have_risk = view.risk && view.risk->positions.size() == view.inputs.size();
    const std::string dash = "<span class=\"dim\">-</span>";
    const auto contract_cells = [&](const PositionInput& in) {
        if (in.contract) {
            const bool call = in.contract->key.type == OptionType::CALL;
            return "<td>" + fixed(static_cast<double>(in.contract->key.strike_paise) / 100.0, 0) +
                   "</td><td class=\"l\">" + pill(call ? Tone::GOOD : Tone::BAD, call ? "CE" : "PE") +
                   "</td><td class=\"l\">" + esc(in.contract->key.expiry_date) + "</td>";
        }
        return "<td>" + dash + "</td><td class=\"l\">" + dash + "</td><td class=\"l\">" +
               pill(Tone::BAD, "UNRESOLVED") + "</td>";
    };
    const auto pnl_of = [&](std::size_t i) {
        return have_risk ? view.risk->positions[i].pnl
                         : position_pnl(view.inputs[i].position, std::nullopt, view.inputs[i].ltp);
    };
    const auto money = [&](const std::optional<double>& v, bool estimated) {
        if (!v) {
            return dash;
        }
        return signed_cell(*v, 2) + (estimated ? "<span class=\"dim\" title=\"estimated at the model price\">~</span>"
                                               : std::string{});
    };

    std::string open_rows;
    std::string closed_rows;
    std::size_t open_count = 0;
    std::size_t closed_count = 0;
    double open_pnl = 0.0;
    double closed_pnl = 0.0;
    for (std::size_t i = 0; i < view.inputs.size(); ++i) {
        const PositionInput& in = view.inputs[i];
        const RiskPosition& p = in.position;
        const PositionRisk* r = have_risk ? &view.risk->positions[i] : nullptr;
        const PositionPnl pnl = pnl_of(i);
        std::string row = "<tr><td class=\"l\"><b>" + esc(printable(p.symbol, 40)) + "</b></td>" +
                          contract_cells(in);
        if (p.net_qty == 0) {
            ++closed_count;
            closed_pnl += pnl.realized.value_or(0.0);
            row += "<td>" + (p.buy_qty ? std::to_string(*p.buy_qty) : dash) + "</td>";
            row += "<td>" + fixed(p.buy_avg, 2) + "</td>";
            row += "<td>" + (p.sell_qty ? std::to_string(*p.sell_qty) : dash) + "</td>";
            row += "<td>" + fixed(p.sell_avg, 2) + "</td>";
            row += "<td>" + money(pnl.realized, false) +
                   (pnl.realized_from_broker ? " <span class=\"dim\">brk</span>" : std::string{}) + "</td>";
            row += "<td>" + money(pnl.realized_fills, false) + "</td></tr>\n";
            closed_rows += row;
            continue;
        }
        ++open_count;
        open_pnl += pnl.total().value_or(0.0);
        const bool g = r != nullptr && r->unit.has_value();
        row += "<td>" + signed_cell(static_cast<double>(p.net_qty), 0) + "</td>";
        row += "<td>" + fixed(pnl.entry, 2) + "</td>";
        std::string ltp_cell = dash;
        if (pnl.implied_ltp) {
            ltp_cell = "<b>" + fixed(*pnl.implied_ltp, 2) + "</b>";
            if (pnl.source == PnlSource::MARKET && in.ltp_age) {
                ltp_cell += " <span class=\"dim\">" + std::to_string(in.ltp_age->count()) + "s</span>";
            } else if (pnl.source == PnlSource::BROKER) {
                ltp_cell += " <span class=\"dim\">brk</span>";
            }
        }
        row += "<td>" + ltp_cell + "</td>";
        row += "<td>" + (g && r->iv ? fixed(*r->iv * 100.0, 1) +
                                          (r->iv_from_market ? std::string{}
                                                             : std::string{"<span class=\"dim\" title=\"assumed IV: no usable live price\">*</span>"})
                                    : dash) +
               "</td>";
        row += "<td>" + money(pnl.unrealized, pnl.unrealized_estimated) + "</td>";
        row += "<td>" + money(pnl.realized, false) + "</td>";
        row += "<td><b>" + money(pnl.total(), pnl.unrealized_estimated) + "</b></td>";
        row += "<td>" + (g ? signed_cell(r->delta, 2) : dash) + "</td>";
        row += "<td>" + (g ? signed_cell(r->gamma, 4) : dash) + "</td>";
        row += "<td>" + (g ? signed_cell(r->theta_per_day, 2) : dash) + "</td>";
        row += "<td>" + (g ? signed_cell(r->vega_per_pct, 2) : dash) + "</td></tr>\n";
        open_rows += row;
    }

    h.append("<h2>Open positions (net qty &ne; 0)</h2><div class=\"scroll\"><table>\n<tr><th class=\"l\">Symbol</th>"
             "<th>Strike</th><th class=\"l\">Type</th><th class=\"l\">Expiry</th><th>Net Qty</th>"
             "<th>Entry</th><th>LTP</th><th>IV %</th><th>Unrealized</th><th>Realized</th>"
             "<th>Total P&amp;L</th><th>Delta</th><th>Gamma</th><th>Theta/day</th><th>Vega</th></tr>\n");
    h.append(open_rows);
    if (open_count == 0) {
        h.append("<tr><td class=\"l\" colspan=\"15\">");
        h.append(view.positions_status.data_utc_seconds
                     ? "<span class=\"dim\">No open positions.</span>"
                     : "<span class=\"neg\">No positions data yet.</span>");
        h.append("</td></tr>\n");
    } else {
        h.append("<tr><th class=\"l\" colspan=\"10\">Open positions total</th><th>" + signed_cell(open_pnl, 2) +
                 "</th><th colspan=\"4\"></th></tr>\n");
    }
    h.append("</table></div>\n");

    if (closed_count != 0) {
        h.append("<h2>Closed today (net qty 0, no margin)</h2><div class=\"scroll\"><table>\n"
                 "<tr><th class=\"l\">Symbol</th><th>Strike</th><th class=\"l\">Type</th>"
                 "<th class=\"l\">Expiry</th><th>Buy Qty</th><th>Buy Avg</th><th>Sell Qty</th>"
                 "<th>Sell Avg</th><th>Realized P&amp;L</th><th>From fills (check)</th></tr>\n");
        h.append(closed_rows);
        h.append("<tr><th class=\"l\" colspan=\"8\">Closed positions total</th><th>" +
                 signed_cell(closed_pnl, 2) + "</th><th></th></tr>\n</table></div>\n");
    }

    // Expiry P&L by settlement level, for the open legs expiring today: at a
    // settlement S every leg is worth its intrinsic value, so what is still to
    // come is sum(qty x (intrinsic(S) - price now)), and the day's total is the
    // P&L now plus that. At S = spot now this is the remaining theta.
    if (view.risk && view.spot) {
        const PortfolioRisk& r = *view.risk;
        struct Leg {
            double qty;
            double strike;
            bool call;
            double price;
        };
        std::vector<Leg> legs;
        std::size_t other = 0;
        for (std::size_t i = 0; i < view.inputs.size() && i < r.positions.size(); ++i) {
            const PositionInput& in = view.inputs[i];
            if (in.position.net_qty == 0) {
                continue;
            }
            const PositionRisk& pr = r.positions[i];
            if (!in.contract || !pr.years || *pr.years >= 1.0 / risk_days_per_year) {
                ++other;
                continue;
            }
            std::optional<double> price = in.ltp ? in.ltp : pr.pnl.implied_ltp;
            if (!price && pr.unit) {
                price = pr.unit->price;
            }
            if (!price) {
                ++other;
                continue;
            }
            legs.push_back(Leg{static_cast<double>(in.position.net_qty),
                               static_cast<double>(in.contract->key.strike_paise) / 100.0,
                               in.contract->key.type == OptionType::CALL, *price});
        }
        if (!legs.empty()) {
            const auto still_to_come = [&legs](double s) {
                double sum = 0.0;
                for (const Leg& l : legs) {
                    const double intrinsic = l.call ? std::max(s - l.strike, 0.0) : std::max(l.strike - s, 0.0);
                    sum += l.qty * (intrinsic - l.price);
                }
                return sum;
            };
            const double now_total = r.total_pnl();
            const double spot = *view.spot;
            const double step = view.strike_step > 0.0 ? view.strike_step : 50.0;
            const double centre = std::round(spot / step) * step;
            std::vector<double> levels;
            // ATM +- 300 points.
            const int span = static_cast<int>(std::lround(300.0 / step));
            for (int k = -span; k <= span; ++k) {
                levels.push_back(centre + k * step);
            }
            levels.push_back(spot);
            std::sort(levels.begin(), levels.end());
            levels.erase(std::unique(levels.begin(), levels.end(),
                                     [](double a, double b) { return std::fabs(a - b) < 0.01; }),
                         levels.end());
            // Day-total breakevens and the best settlement, on a 1-point grid.
            std::vector<double> breakevens;
            double best_level = levels.front();
            double best_total = now_total + still_to_come(best_level);
            const double lo = levels.front();
            const double hi = levels.back();
            double prev = best_total;
            for (double s = lo + 1.0; s <= hi + 0.5; s += 1.0) {
                const double cur = now_total + still_to_come(s);
                if ((prev < 0.0) != (cur < 0.0)) {
                    breakevens.push_back(s - 1.0 + prev / (prev - cur));
                }
                if (cur > best_total) {
                    best_total = cur;
                    best_level = s;
                }
                prev = cur;
            }
            double max_abs = 0.0;
            for (const double s : levels) {
                max_abs = std::max(max_abs, std::fabs(now_total + still_to_come(s)));
            }
            h.append("<h2>If NIFTY expires at&hellip; (legs expiring today)</h2>\n<div class=\"banner\">");
            h.append("Still to come if NIFTY settles here now: <b>" + signed_fixed(still_to_come(spot), 0) +
                     "</b> &middot; best settlement ~" + fixed(best_level, 0) + " (day total " +
                     signed_fixed(best_total, 0) + ")");
            if (breakevens.empty()) {
                h.append(" &middot; no day-total breakeven in " + fixed(lo, 0) + "&ndash;" + fixed(hi, 0));
            } else {
                h.append(" &middot; day-total breakeven at");
                for (const double b : breakevens) {
                    h.append(" ~" + fixed(b, 0));
                }
            }
            if (other != 0) {
                h.append(" &middot; " + std::to_string(other) + " open leg(s) of later expiries not included");
            }
            h.append("</div>\n<div class=\"scroll\"><table class=\"heat\">\n<tr><th class=\"l\">NIFTY at expiry</th>"
                     "<th>vs now (pts)</th><th>Still to come (Rs)</th><th>Day total P&amp;L (Rs)</th></tr>\n");
            for (const double s : levels) {
                const bool is_now = std::fabs(s - spot) < 0.01;
                const double rest = still_to_come(s);
                const double total = now_total + rest;
                h.append(std::string{"<tr><th class=\"l\">"} + (is_now ? "<b>" : "") + fixed(s, is_now ? 2 : 0) +
                         (is_now ? " (now)</b>" : "") + "</th><td>" + signed_fixed(s - spot, 0) + "</td><td" +
                         heat_style(rest, max_abs) + ">" + signed_fixed(rest, 0) + "</td><td" +
                         heat_style(total, max_abs) + ">" + signed_fixed(total, 0) + "</td></tr>\n");
            }
            h.append("</table></div>\n");
        }
    }

    // Stress grid.
    if (view.risk) {
        const PortfolioRisk& r = *view.risk;
        double max_abs = 0.0;
        for (const auto& row : r.stress) {
            for (const double v : row) {
                max_abs = std::max(max_abs, std::fabs(v));
            }
        }
        h.append("<h2>Stress P&amp;L (Rs, full revaluation)</h2><div class=\"scroll\">"
                 "<table class=\"heat\">\n<tr><th class=\"l\">IV \\ Spot</th>");
        for (const double s : risk_spot_shocks) {
            h.append("<th>" + signed_fixed(s * 100.0, 0) + "%</th>");
        }
        h.append("</tr>\n");
        for (std::size_t v = 0; v < risk_vol_shocks.size(); ++v) {
            h.append("<tr><th class=\"l\">" + signed_fixed(risk_vol_shocks[v] * 100.0, 0) + "% IV</th>");
            for (std::size_t s = 0; s < risk_spot_shocks.size(); ++s) {
                h.append("<td" + heat_style(r.stress[v][s], max_abs) + ">" +
                         signed_fixed(r.stress[v][s], 0) + "</td>");
            }
            h.append("</tr>\n");
        }
        h.append("</table></div>\n");
    }

    h.append("<footer>Greeks, stress and the margin estimate use each leg's own implied vol, solved from its "
             "live price (IV % column); a leg without a usable price uses the assumed IV (marked *). "
             "Greeks are per position (net qty &times; per unit). Entry = sell avg (short) "
             "or buy avg (long). Realized = the broker's figure (brk) when it is given and not 0, else "
             "matched qty &times; (sell avg &minus; buy avg); the fills figure is shown beside it as a check. "
             "Unrealized = (LTP &minus; entry) &times; qty at the live price from the Dhan recorder; without "
             "one, the broker's MTM when it is not 0, else (model &minus; entry) &times; qty, marked ~ (an "
             "estimate at the assumed IV). LTP = last traded price with its age, or entry + broker "
             "unrealized / qty (brk). Margin figures are the broker's RMS figures as reported. Exchange holidays are not known. No order can be "
             "placed from this page.</footer>\n");
    h.append("</div></body>\n</html>\n");
    return h;
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

namespace {

// A file path of 1..max_master_path_size characters ending in .html or .htm
// (any case).
bool is_valid_html_out(std::string_view path) noexcept
{
    if (path.empty() || path.size() > max_master_path_size) {
        return false;
    }
    const auto ends_with = [path](std::string_view suffix) {
        if (path.size() <= suffix.size()) {
            return false;
        }
        const std::string_view tail = path.substr(path.size() - suffix.size());
        for (std::size_t i = 0; i < suffix.size(); ++i) {
            char c = tail[i];
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
            if (c != suffix[i]) {
                return false;
            }
        }
        return true;
    };
    return ends_with(".html") || ends_with(".htm");
}

}  // namespace

bool is_valid_client_id(std::string_view id) noexcept
{
    if (id.empty() || id.size() > max_client_id_size) {
        return false;
    }
    for (const char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::variant<RiskOptions, DrillArgFailure>
parse_risk_arguments(std::span<const std::string_view> args) noexcept
{
    try {
        RiskOptions o;
        std::set<std::string, std::less<>> seen;
        const std::size_t none = args.size();
        for (std::size_t i = 0; i < args.size(); ++i) {
            const std::string_view arg = args[i];
            const auto refuse = [i](DrillArgError kind, std::string_view flag) {
                return DrillArgFailure{kind, i, flag};
            };

            // Flags without a value.
            constexpr std::string_view bare[] = {flag_execute_dashboard, flag_no_ansi, flag_list_fields};
            if (const auto* b = std::find(std::begin(bare), std::end(bare), arg); b != std::end(bare)) {
                if (!seen.emplace(*b).second) {
                    return refuse(DrillArgError::DUPLICATE, *b);
                }
                if (*b == flag_execute_dashboard) {
                    o.execute = true;
                } else if (*b == flag_no_ansi) {
                    o.ansi = false;
                } else {
                    o.list_fields = true;
                }
                continue;
            }
            if (!arg.starts_with("--")) {
                return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});
            }
            const std::size_t eq = arg.find('=');
            const std::string_view name = arg.substr(0, eq);
            if (const auto* b = std::find(std::begin(bare), std::end(bare), name); b != std::end(bare)) {
                return refuse(DrillArgError::MALFORMED, *b);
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

            constexpr std::string_view flags[] = {
                flag_auth_id,        flag_rest_base_uri,   flag_session_path,
                flag_positions_path, flag_balance_path,    flag_dealer_client_id,
                flag_balance_client_id,
                flag_dhan_master,    flag_xts_master,      flag_spot_file,
                flag_iv,             flag_rate,            flag_refresh_seconds,
                flag_spot_max_age_s, flag_strike_step,     flag_max_refreshes,
                flag_html_out,       flag_feed_uri,        flag_ltp_file,
                flag_day_html_out,   flag_pnl_html};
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
                if (!std::holds_alternative<Endpoint>(parse_endpoint(value, Scheme::HTTPS)) ||
                    value.find('?') != std::string_view::npos) {
                    return invalid();
                }
                o.rest_base_uri = std::string{value};
                o.config.set(std::string{key_rest_base_uri}, std::string{value});
            } else if (flag == flag_session_path || flag == flag_positions_path ||
                       flag == flag_balance_path) {
                if (!is_valid_drill_path(value)) {
                    return invalid();
                }
                std::optional<std::string>& target = flag == flag_session_path    ? o.session_path
                                                      : flag == flag_positions_path ? o.positions_path
                                                                                    : o.balance_path;
                target = std::string{value};
            } else if (flag == flag_dealer_client_id || flag == flag_balance_client_id) {
                if (!is_valid_client_id(value)) {
                    return invalid();
                }
                (flag == flag_dealer_client_id ? o.dealer_client_id : o.balance_client_id) = std::string{value};
            } else if (flag == flag_dhan_master || flag == flag_xts_master ||
                       flag == flag_spot_file || flag == flag_ltp_file) {
                if (value.empty() || value.size() > max_master_path_size) {
                    return invalid();
                }
                std::optional<std::string>& target = flag == flag_dhan_master  ? o.dhan_master
                                                      : flag == flag_xts_master ? o.xts_master
                                                      : flag == flag_ltp_file   ? o.ltp_file
                                                                                : o.spot_file;
                target = std::string{value};
            } else if (flag == flag_feed_uri) {
                if (!std::holds_alternative<Endpoint>(parse_endpoint(value, Scheme::WSS))) {
                    return invalid();
                }
                o.feed_uri = std::string{value};
                o.config.set(std::string{key_dhan_feed_uri}, std::string{value});
            } else if (flag == flag_html_out || flag == flag_day_html_out || flag == flag_pnl_html) {
                if (!is_valid_html_out(value)) {
                    return invalid();
                }
                (flag == flag_html_out ? o.html_out : flag == flag_day_html_out ? o.day_html_out : o.pnl_html) =
                    std::string{value};
            } else if (flag == flag_iv || flag == flag_rate || flag == flag_strike_step) {
                const std::optional<double> d = parse_decimal(value);
                if (!d) {
                    return invalid();
                }
                if (flag == flag_iv) {
                    if (*d < min_risk_iv || *d > max_risk_iv) {
                        return invalid();
                    }
                    o.parameters.vol = *d;
                } else if (flag == flag_rate) {
                    if (*d < 0.0 || *d > max_risk_rate) {
                        return invalid();
                    }
                    o.parameters.rate = *d;
                } else {
                    if (*d <= 0.0 || *d > 10000.0) {
                        return invalid();
                    }
                    o.strike_step = *d;
                }
            } else {
                const std::optional<std::uint64_t> n = parse_unsigned(value, 7);
                if (!n) {
                    return invalid();
                }
                if (flag == flag_refresh_seconds) {
                    if (*n < min_refresh_seconds || *n > max_refresh_seconds) {
                        return invalid();
                    }
                    o.refresh_seconds = static_cast<std::uint32_t>(*n);
                } else if (flag == flag_spot_max_age_s) {
                    if (*n < 1 || *n > 300) {
                        return invalid();
                    }
                    o.spot_max_age = std::chrono::seconds{static_cast<long long>(*n)};
                } else {
                    if (*n < 1 || *n > 1000000) {
                        return invalid();
                    }
                    o.max_refreshes = *n;
                }
            }
        }

        const std::pair<std::string_view, bool> required[] = {
            {flag_rest_base_uri, o.rest_base_uri.has_value()},
            {flag_session_path, o.session_path.has_value()},
            {flag_positions_path, o.positions_path.has_value()},
            {flag_balance_path, o.balance_path.has_value()},
            {flag_dhan_master, o.dhan_master.has_value()},
            {flag_xts_master, o.xts_master.has_value()},
            {flag_spot_file, o.spot_file.has_value()},
        };
        for (const auto& [flag, given] : required) {
            if (!given) {
                return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag};
            }
        }
        return o;
    } catch (...) {
        return DrillArgFailure{DrillArgError::OUT_OF_MEMORY, args.size(), {}};
    }
}

std::optional<DrillGuardRefusal> check_risk_guard(const RiskOptions& options) noexcept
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
// Command-line driver
// ---------------------------------------------------------------------------

std::string_view risk_usage() noexcept
{
    return "usage: live_risk_dashboard --execute-dashboard --auth-id=<gate id>\n"
           "  --rest-base-uri=<https base URI> --session-path=</path>\n"
           "  --positions-path=</path> --balance-path=</path> [--dealer-client-id=<id>]\n"
           "  [--balance-client-id=<id>]\n"
           "  --dhan-master=<file> --xts-master=<file> --spot-file=<health file>\n"
           "  [--iv=<0.01..2.0>] [--rate=<0..0.25>] [--refresh-seconds=<1..60>]\n"
           "  [--spot-max-age-s=<1..300>] [--strike-step=<rupees>] [--max-refreshes=<n>]\n"
           "  [--no-ansi] [--html-out=<file.html>] [--day-html-out=<file.html>]\n"
           "  [--pnl-html=<file.html>] [--ltp-file=<recorder ltp_snapshot.json>]\n"
           "  [--feed-uri=<wss URI>] [--list-fields] [--LT_KEY=value ...]\n"
           "Read-only: one session login, then GETs of positions and balance only. Prices\n"
           "come from the Dhan recorder's snapshot file (--ltp-file, preferred), or else\n"
           "from a market-data feed subscription for the open positions (--feed-uri).\n"
           "Credentials come only from RISK_REST_APP_KEY and RISK_REST_SECRET_KEY (and, with\n"
           "--feed-uri, RISK_FEED_TOKEN and RISK_FEED_CLIENT_ID); each is removed once read. Limits (LT_*), the session vocabulary (LT_DRILL_*), the\n"
           "positions and balance vocabulary (LT_RISK_*), and the master formats (LT_MAP_*)\n"
           "come from --LT_KEY=value or the environment, with no defaults. Running against a\n"
           "real endpoint needs its own run gate (ADR-0005 H11).";
}

namespace {

void append_field(std::string& out, std::string_view name, std::string_view value)
{
    out.push_back(' ');
    out.append(name);
    out.push_back('=');
    out.append(value);
}

std::string refusal(std::string_view what, std::string_view kind)
{
    std::string line = "risk refused:";
    append_field(line, what, kind);
    return line;
}

int config_failure(RiskEnvironment& environment, const ConfigError& error)
{
    std::string line = refusal("config_error", to_string(error.kind));
    if (!error.key.empty()) {
        append_field(line, "key", error.key);
    }
    environment.err(line);
    return risk_exit_setup_failed;
}

// The session vocabulary is the drill's (LT_DRILL_*). The drill's order array
// path is not used here, so "$" stands in when it is not configured.
class SessionDefaults final : public ConfigSource {
  public:
    std::optional<std::string> get(std::string_view key) const noexcept override
    {
        try {
            if (key == key_drill_orders_array_path) {
                return std::string{"$"};
            }
        } catch (...) {
        }
        return std::nullopt;
    }
};

RiskFetchStatus status_of(const std::optional<RiskFetchError>& error, milliseconds latency,
                          std::optional<std::int64_t> data_utc_seconds, bool ok)
{
    RiskFetchStatus s;
    s.ok = ok;
    s.error = error;
    if (error) {
        s.http_status = error->http_status;
    } else if (ok) {
        s.http_status = http_ok;
    }
    s.latency = latency;
    s.data_utc_seconds = data_utc_seconds;
    return s;
}

int run_cli(std::span<const std::string_view> args, RiskEnvironment& environment)
{
    auto parsed = parse_risk_arguments(args);
    if (const auto* failure = std::get_if<DrillArgFailure>(&parsed)) {
        std::string line = refusal("argument_error", to_string(failure->kind));
        if (failure->argument < args.size()) {
            append_field(line, "argument", std::to_string(failure->argument + 1));
        }
        if (!failure->flag.empty()) {
            append_field(line, "flag", failure->flag);
        }
        environment.err(line);
        environment.err(risk_usage());
        return risk_exit_refused;
    }
    const RiskOptions& options = std::get<RiskOptions>(parsed);
    if (const std::optional<DrillGuardRefusal> refused = check_risk_guard(options)) {
        environment.err(refusal("guard", to_string(*refused)));
        environment.err(risk_usage());
        return risk_exit_refused;
    }

    // Configuration first: no credential is read and no transport is created
    // while any value is wrong.
    const LayeredConfigSource source{options.config, environment.configuration()};
    auto rest_loaded = load_rest_config(source);
    if (const auto* e = std::get_if<ConfigError>(&rest_loaded)) {
        return config_failure(environment, *e);
    }
    const RestConfig rest_config = std::get<RestConfig>(std::move(rest_loaded));
    const SessionDefaults defaults;
    const LayeredConfigSource session_source{source, defaults};
    auto session_vocabulary = load_drill_rest_vocabulary(session_source);
    if (const auto* e = std::get_if<ConfigError>(&session_vocabulary)) {
        return config_failure(environment, *e);
    }
    auto vocabulary = load_risk_vocabulary(source);
    if (const auto* e = std::get_if<ConfigError>(&vocabulary)) {
        return config_failure(environment, *e);
    }
    RiskPlan plan;
    plan.session_vocabulary = std::get<DrillRestVocabulary>(std::move(session_vocabulary));
    plan.vocabulary = std::get<RiskVocabulary>(std::move(vocabulary));
    if ((options.dealer_client_id || options.balance_client_id) && !plan.vocabulary.client_id_param) {
        return config_failure(environment, ConfigError{ConfigErrorKind::MISSING,
                                                       std::string{key_risk_client_id_param}});
    }
    const std::optional<std::string> client_param =
        options.dealer_client_id ? plan.vocabulary.client_id_param : std::nullopt;
    const std::optional<std::string> balance_client =
        options.balance_client_id ? options.balance_client_id : options.dealer_client_id;
    const std::optional<std::string> balance_param =
        balance_client ? plan.vocabulary.client_id_param : std::nullopt;
    const std::pair<std::string_view, std::optional<std::string>> targets[] = {
        {flag_session_path,
         compose_risk_target(rest_config, *options.rest_base_uri, *options.session_path, {},
                             std::nullopt, std::nullopt)},
        {flag_positions_path,
         compose_risk_target(rest_config, *options.rest_base_uri, *options.positions_path,
                             plan.vocabulary.positions_static_params, client_param,
                             options.dealer_client_id)},
        {flag_balance_path,
         compose_risk_target(rest_config, *options.rest_base_uri, *options.balance_path,
                             plan.vocabulary.balance_static_params, balance_param,
                             balance_client)},
    };
    for (const auto& [flag, target] : targets) {
        if (!target) {
            return config_failure(environment,
                                  ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{flag}});
        }
    }
    plan.session_target = *targets[0].second;
    plan.positions_target = *targets[1].second;
    plan.balance_target = *targets[2].second;
    if (options.day_html_out) {
        const std::optional<std::string> day_target =
            plan.vocabulary.day_positions_static_params.empty()
                ? std::nullopt
                : compose_risk_target(rest_config, *options.rest_base_uri, *options.positions_path,
                                      plan.vocabulary.day_positions_static_params, client_param,
                                      options.dealer_client_id);
        if (!day_target) {
            return config_failure(environment,
                                  ConfigError{ConfigErrorKind::INVALID_VALUE,
                                              std::string{key_risk_day_positions_static_params}});
        }
        plan.day_positions_target = *day_target;
    }

    auto dhan_format = load_master_format(source, master_prefix_dhan);
    if (const auto* e = std::get_if<ConfigError>(&dhan_format)) {
        return config_failure(environment, *e);
    }
    auto xts_format = load_master_format(source, master_prefix_xts);
    if (const auto* e = std::get_if<ConfigError>(&xts_format)) {
        return config_failure(environment, *e);
    }
    InstrumentMapper mapper{std::get<MasterFormat>(std::move(dhan_format)),
                            std::get<MasterFormat>(std::move(xts_format))};
    const std::pair<std::string_view, const std::string*> masters[] = {
        {"DHAN", &*options.dhan_master}, {"XTS", &*options.xts_master}};
    for (const auto& [name, path] : masters) {
        auto content = environment.read_master(*path);
        if (const auto* e = std::get_if<MasterFileError>(&content)) {
            std::string line = refusal("file_error", to_string(*e));
            append_field(line, "master", name);
            environment.err(line);
            return risk_exit_setup_failed;
        }
        const std::string& text = std::get<std::string>(content);
        auto loaded = name == "DHAN" ? mapper.load_dhan_master(text) : mapper.load_xts_master(text);
        if (const auto* e = std::get_if<MasterLoadError>(&loaded)) {
            std::string line = refusal("master_error", to_string(e->kind));
            append_field(line, "master", name);
            append_field(line, "line", std::to_string(e->line));
            environment.err(line);
            return risk_exit_setup_failed;
        }
    }

    // The live price feed (optional; not with --list-fields).
    // The recorder's snapshot (--ltp-file) replaces the feed connection.
    const bool feed_enabled = options.feed_uri.has_value() && !options.ltp_file && !options.list_fields;
    std::optional<StreamConfig> feed_config;
    std::optional<DhanVocabulary> dhan_vocabulary;
    std::uint8_t feed_segment = 0;
    if (feed_enabled) {
        auto loaded = load_stream_config(source, key_dhan_feed_uri);
        if (const auto* e = std::get_if<ConfigError>(&loaded)) {
            return config_failure(environment, *e);
        }
        feed_config = std::get<StreamConfig>(std::move(loaded));
        auto dv = load_dhan_vocabulary(source);
        if (const auto* e = std::get_if<ConfigError>(&dv)) {
            return config_failure(environment, *e);
        }
        dhan_vocabulary = std::get<DhanVocabulary>(std::move(dv));
        const std::optional<std::string> raw = source.get(key_risk_feed_segment);
        if (!raw || raw->empty()) {
            return config_failure(environment,
                                  ConfigError{ConfigErrorKind::MISSING, std::string{key_risk_feed_segment}});
        }
        const std::optional<std::uint64_t> segment = parse_unsigned(*raw, 3);
        // The segment must be one the feed vocabulary can encode.
        if (!segment || *segment > 255 ||
            !DhanFeedProtocol{*dhan_vocabulary}.encode(DhanFeedSubscription{
                DhanFeedMode::TICKER, {DhanFeedInstrument{static_cast<std::uint8_t>(*segment), 1}}})) {
            return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                           std::string{key_risk_feed_segment}});
        }
        feed_segment = static_cast<std::uint8_t>(*segment);
    }

    std::unique_ptr<HttpTransportPort> rest;
    std::unique_ptr<DhanFeedTransportPort> feed;
    std::optional<Credential> token;
    {
        // The application credentials live only until the login is done.
        auto taken = environment.take_rest_credentials();
        if (const auto* f = std::get_if<DrillCredentialFailure>(&taken)) {
            std::string line = refusal("credential_error", to_string(f->kind));
            append_field(line, "variable", f->variable);
            environment.err(line);
            return risk_exit_setup_failed;
        }
        const DrillRestCredentials credentials = std::get<DrillRestCredentials>(std::move(taken));
        std::optional<WinDhanFeedTransport::Credentials> feed_credentials;
        if (feed_enabled) {
            auto feed_taken = environment.take_feed_credentials();
            if (const auto* f = std::get_if<DrillCredentialFailure>(&feed_taken)) {
                std::string line = refusal("credential_error", to_string(f->kind));
                append_field(line, "variable", f->variable);
                environment.err(line);
                return risk_exit_setup_failed;
            }
            feed_credentials.emplace(std::get<WinDhanFeedTransport::Credentials>(std::move(feed_taken)));
        }
        auto made = environment.make_rest_transport(rest_config);
        if (const auto* e = std::get_if<StartupError>(&made)) {
            std::string line = refusal("startup_error", to_string(e->kind));
            append_field(line, "transport", "REST");
            append_field(line, "os_error", std::to_string(e->os_error));
            environment.err(line);
            return risk_exit_setup_failed;
        }
        rest = std::get<std::unique_ptr<HttpTransportPort>>(std::move(made));
        if (feed_enabled) {
            auto made_feed = environment.make_feed_transport(*feed_config, std::move(*dhan_vocabulary),
                                                             std::move(*feed_credentials));
            if (const auto* e = std::get_if<StartupError>(&made_feed)) {
                std::string line = refusal("startup_error", to_string(e->kind));
                append_field(line, "transport", "FEED");
                append_field(line, "os_error", std::to_string(e->os_error));
                environment.err(line);
                return risk_exit_setup_failed;
            }
            feed = std::get<std::unique_ptr<DhanFeedTransportPort>>(std::move(made_feed));
        }

        RiskFetchResult<Credential> login =
            RiskDashboard::login(plan, *rest, credentials, environment.clock());
        if (auto* e = std::get_if<RiskFetchError>(&login.value)) {
            std::string line = "risk session result=FAIL";
            append_field(line, "error", to_string(e->kind));
            append_field(line, "error_code", std::to_string(static_cast<unsigned>(e->kind)));
            if (e->http_status) {
                append_field(line, "http_status", std::to_string(*e->http_status));
            }
            if (e->parse) {
                append_field(line, "parse_error", to_string(e->parse->kind));
            }
            append_field(line, "latency_ms", std::to_string(login.latency.count()));
            environment.err(line);
            return risk_exit_session_failed;
        }
        token.emplace(std::get<Credential>(std::move(login.value)));
    }

    if (options.list_fields) {
        // Field names and types only: no value is printed.
        for (const bool balance : {false, true}) {
            auto listed = RiskDashboard::fetch_field_list(plan, *rest, *token, environment.clock(), balance);
            std::string head = "risk fields response=";
            head.append(balance ? "BALANCE" : "POSITIONS");
            if (const auto* e = std::get_if<RiskFetchError>(&listed.value)) {
                append_field(head, "error", to_string(e->kind));
                if (e->http_status) {
                    append_field(head, "http_status", std::to_string(*e->http_status));
                }
                environment.err(head);
                continue;
            }
            const auto& lines = std::get<std::vector<std::string>>(listed.value);
            append_field(head, "fields", std::to_string(lines.size()));
            environment.err(head);
            for (const std::string& line : lines) {
                environment.err("  " + line);
            }
        }
        return risk_exit_stopped;
    }

    // Live prices: the open positions' contracts on the feed (Ticker mode).
    struct Tick {
        double price;
        std::chrono::steady_clock::time_point at;
    };
    std::vector<std::int32_t> subscribed;  // Sorted.
    std::map<std::int32_t, Tick> prices;
    FeedView feed_view;
    std::chrono::steady_clock::time_point opened_at{};
    const auto drain_feed = [&](bool count_disconnects) {
        if (!feed) {
            return;
        }
        for (std::size_t n = 0; n < 100000; ++n) {
            std::optional<DhanFeedFrame> frame = feed->poll();
            if (!frame) {
                return;
            }
            switch (frame->kind) {
            case DhanFeedFrameKind::CONNECTED:
                feed_view.connected = true;
                break;
            case DhanFeedFrameKind::DISCONNECTED:
                if (count_disconnects && feed_view.connected) {
                    ++feed_view.disconnects;
                }
                feed_view.connected = false;
                break;
            case DhanFeedFrameKind::HEARTBEAT:
                break;
            case DhanFeedFrameKind::PACKET:
                if (const std::optional<std::uint16_t> reason = read_feed_disconnect(frame->payload)) {
                    feed_view.last_reason = reason;
                    if (feed_disconnect_is_fatal(*reason) && !feed_view.halted) {
                        // No reconnect can fix it; stop retrying (and stop
                        // using the account's connections).
                        feed_view.halted = true;
                        feed->close();
                    }
                    break;
                }
                if (const std::optional<FeedPrice> p = read_feed_price(frame->payload)) {
                    if (p->exchange_segment == feed_segment &&
                        std::binary_search(subscribed.begin(), subscribed.end(), p->security_id)) {
                        prices[p->security_id] = Tick{p->last_price, environment.clock().now()};
                    }
                }
                break;
            }
        }
    };
    const auto open_feed = [&] {
        feed_view.connected = false;
        opened_at = environment.clock().now();
        if (subscribed.empty()) {
            return;
        }
        DhanFeedSubscription subscription{DhanFeedMode::TICKER, {}};
        for (const std::int32_t id : subscribed) {
            subscription.instruments.push_back(DhanFeedInstrument{feed_segment, id});
        }
        (void)feed->open(subscription);  // NOT_STARTED shows as DOWN; retried below.
    };
    const auto close_feed = [&] {
        if (feed) {
            feed->close();
            drain_feed(false);
            feed_view.connected = false;
        }
    };
    // Subscribes to exactly the open positions' contracts; reopens a feed that
    // has stayed down for 30 s.
    const auto update_feed = [&](const std::vector<PositionInput>& inputs) {
        if (!feed || feed_view.halted) {
            return;
        }
        std::vector<std::int32_t> wanted;
        for (const PositionInput& in : inputs) {
            if (in.position.net_qty != 0 && in.contract &&
                in.contract->dhan_security_id <= static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
                wanted.push_back(static_cast<std::int32_t>(in.contract->dhan_security_id));
            }
        }
        std::sort(wanted.begin(), wanted.end());
        wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
        if (wanted != subscribed) {
            if (!subscribed.empty()) {
                close_feed();
            }
            subscribed = std::move(wanted);
            std::erase_if(prices, [&subscribed](const auto& kv) {
                return !std::binary_search(subscribed.begin(), subscribed.end(), kv.first);
            });
            open_feed();
        } else if (!subscribed.empty() && !feed_view.connected &&
                   environment.clock().now() - opened_at > std::chrono::seconds{30}) {
            close_feed();
            open_feed();
        }
    };

    DashboardView view;
    view.parameters = options.parameters;
    view.strike_step = options.strike_step;
    view.ansi = options.ansi;
    bool html_failed = false;
    // Rewrites the HTML page, if one was asked for; reports the first failure
    // only, and keeps running (the console is unaffected).
    const auto write_html = [&] {
        if (!options.html_out) {
            return;
        }
        if (!environment.write_snapshot(*options.html_out,
                                        render_dashboard_html(view, options.refresh_seconds)) &&
            !html_failed) {
            html_failed = true;
            environment.err("risk html_error=WRITE_FAILED");
        }
    };
    // Second page: intraday positions, same session, same spot / margin / prices.
    const auto base_name = [](const std::string& path) {
        const std::size_t cut = path.find_last_of("/\\");
        return cut == std::string::npos ? path : path.substr(cut + 1);
    };
    RiskPlan day_plan = plan;
    day_plan.positions_target = plan.day_positions_target;
    DashboardView day_view;
    std::vector<PositionInput> day_inputs;
    std::optional<std::int64_t> day_positions_at;
    bool have_day_positions = false;
    RiskFetchStatus day_status;
    if (options.day_html_out) {
        view.title = "Overall positions (all days, net)";
        if (options.html_out) {
            view.links.emplace_back("Intraday", base_name(*options.day_html_out));
            view.links.emplace_back("Overall (all days)", std::string{});
        }
    }
    // Third tab: the strategy P&L page (written by another process).
    if (options.pnl_html && options.html_out) {
        if (view.links.empty()) {
            view.links.emplace_back("Positions", std::string{});
        }
        view.links.emplace_back("Strategy P&L", base_name(*options.pnl_html));
    }
    const auto write_day_html = [&] {
        if (!options.day_html_out) {
            return;
        }
        if (!environment.write_snapshot(*options.day_html_out,
                                        render_dashboard_html(day_view, options.refresh_seconds)) &&
            !html_failed) {
            html_failed = true;
            environment.err("risk html_error=WRITE_FAILED");
        }
    };
    const auto stop = [&] {
        close_feed();
        view.stopped = true;
        write_html();
        day_view.stopped = true;
        write_day_html();
        return risk_exit_stopped;
    };
    std::optional<std::int64_t> positions_at;
    std::optional<std::int64_t> margin_at;
    bool have_positions = false;
    const milliseconds period{static_cast<long long>(options.refresh_seconds) * 1000};

    for (std::uint64_t refresh = 1;; ++refresh) {
        const auto started = environment.clock().now();
        const std::int64_t now_ns = environment.now_utc_ns();
        const std::int64_t now_s = floor_div(now_ns, 1000000000LL);
        view.now_utc_seconds = now_s;
        view.refresh = refresh;

        // Spot.
        std::optional<SpotReading> reading;
        std::optional<std::chrono::seconds> age;
        if (std::optional<SpotFile> file = environment.read_spot_file(*options.spot_file)) {
            reading = parse_health_spot(file->content);
            age = file->age;
        }
        view.spot_status = classify_spot(reading, age, now_ns, options.spot_max_age);
        view.spot = reading ? std::optional<double>{reading->spot} : std::nullopt;

        // Positions and balance (GET only).
        RiskFetchResult<std::vector<RiskPosition>> positions =
            RiskDashboard::fetch_positions(plan, *rest, *token, environment.clock());
        if (auto* list = std::get_if<std::vector<RiskPosition>>(&positions.value)) {
            view.inputs.clear();
            view.inputs.reserve(list->size());
            for (RiskPosition& p : *list) {
                std::optional<MappedInstrument> contract = mapper.resolve_xts_id(p.instrument_id);
                view.inputs.push_back(PositionInput{std::move(p), std::move(contract)});
            }
            positions_at = now_s;
            have_positions = true;
            view.positions_status = status_of(std::nullopt, positions.latency, positions_at, true);
        } else {
            view.positions_status = status_of(std::get<RiskFetchError>(positions.value),
                                              positions.latency, positions_at, false);
        }
        RiskFetchResult<MarginSnapshot> margin =
            RiskDashboard::fetch_margin(plan, *rest, *token, environment.clock());
        if (const auto* m = std::get_if<MarginSnapshot>(&margin.value)) {
            view.margin = *m;
            margin_at = now_s;
            view.margin_status = status_of(std::nullopt, margin.latency, margin_at, true);
        } else {
            view.margin_status = status_of(std::get<RiskFetchError>(margin.value), margin.latency,
                                           margin_at, false);
        }

        // Live prices for the open positions.
        if (feed) {
            update_feed(view.inputs);
            drain_feed(true);
            const auto now = environment.clock().now();
            feed_view.subscribed = subscribed.size();
            feed_view.priced = 0;
            for (PositionInput& in : view.inputs) {
                in.ltp.reset();
                in.ltp_age.reset();
                if (in.position.net_qty == 0 || !in.contract) {
                    continue;
                }
                const auto it = prices.find(static_cast<std::int32_t>(in.contract->dhan_security_id));
                if (it != prices.end()) {
                    in.ltp = it->second.price;
                    in.ltp_age = std::chrono::duration_cast<std::chrono::seconds>(now - it->second.at);
                }
            }
            for (const std::int32_t id : subscribed) {
                feed_view.priced += prices.count(id) != 0 ? 1U : 0U;
            }
            view.feed = feed_view;
        }

        // Live prices from the recorder's snapshot (no connection of our own).
        const auto price_from_recorder = [&](DashboardView& pv) {
            FeedView recorder_view;
            recorder_view.recorder = true;
            std::optional<RecorderSnapshot> snapshot;
            if (std::optional<SpotFile> file = environment.read_spot_file(*options.ltp_file)) {
                snapshot = parse_recorder_snapshot(file->content);
            }
            const std::chrono::seconds max_age = recorder_snapshot_max_age;
            if (snapshot) {
                const std::int64_t age_ns = now_ns - snapshot->written_utc_ns;
                recorder_view.snapshot_age = std::chrono::seconds{floor_div(std::max<std::int64_t>(age_ns, 0), 1000000000LL)};
                recorder_view.connected = age_ns <= max_age.count() * 1000000000LL && age_ns >= -5000000000LL;
            }
            for (PositionInput& in : pv.inputs) {
                in.ltp.reset();
                in.ltp_age.reset();
                if (in.position.net_qty == 0 || !in.contract) {
                    continue;
                }
                ++recorder_view.subscribed;
                if (!snapshot || !recorder_view.connected ||
                    in.contract->dhan_security_id > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                    continue;
                }
                const auto it = snapshot->prices.find(
                    {recorder_option_segment, static_cast<std::int64_t>(in.contract->dhan_security_id)});
                if (it != snapshot->prices.end()) {
                    in.ltp = it->second.ltp;
                    in.ltp_age = std::chrono::seconds{
                        floor_div(std::max<std::int64_t>(now_ns - it->second.receive_utc_ns, 0), 1000000000LL)};
                    ++recorder_view.priced;
                }
            }
            pv.feed = recorder_view;
        };
        if (options.ltp_file) {
            price_from_recorder(view);
        }

        // Analytics only on a fresh spot; P&L always.
        if (view.spot_status == SpotStatus::FRESH && have_positions && view.spot) {
            view.risk = compute_portfolio_risk(view.inputs, *view.spot, now_s, view.parameters);
        } else {
            view.risk.reset();
        }

        environment.present(render_dashboard(view));
        write_html();

        // Intraday page.
        if (options.day_html_out) {
            RiskFetchResult<std::vector<RiskPosition>> day =
                RiskDashboard::fetch_positions(day_plan, *rest, *token, environment.clock());
            if (auto* list = std::get_if<std::vector<RiskPosition>>(&day.value)) {
                day_inputs.clear();
                day_inputs.reserve(list->size());
                for (RiskPosition& p : *list) {
                    std::optional<MappedInstrument> contract = mapper.resolve_xts_id(p.instrument_id);
                    day_inputs.push_back(PositionInput{std::move(p), std::move(contract)});
                }
                day_positions_at = now_s;
                have_day_positions = true;
                day_status = status_of(std::nullopt, day.latency, day_positions_at, true);
            } else {
                day_status = status_of(std::get<RiskFetchError>(day.value), day.latency,
                                       day_positions_at, false);
            }
            day_view = view;
            day_view.title = "Intraday positions (today)";
            day_view.links.clear();
            if (options.html_out) {
                day_view.links.emplace_back("Intraday", std::string{});
                day_view.links.emplace_back("Overall (all days)", base_name(*options.html_out));
                if (options.pnl_html) {
                    day_view.links.emplace_back("Strategy P&L", base_name(*options.pnl_html));
                }
            }
            day_view.inputs = day_inputs;
            day_view.positions_status = day_status;
            if (options.ltp_file) {
                price_from_recorder(day_view);
            } else {
                day_view.feed.reset();
            }
            if (day_view.spot_status == SpotStatus::FRESH && have_day_positions && day_view.spot) {
                day_view.risk =
                    compute_portfolio_risk(day_view.inputs, *day_view.spot, now_s, day_view.parameters);
            } else {
                day_view.risk.reset();
            }
            write_day_html();
        }

        if (options.max_refreshes && refresh >= *options.max_refreshes) {
            return stop();
        }
        const milliseconds spent = elapsed_ms(started, environment.clock().now());
        const milliseconds wait = spent >= period ? milliseconds{0} : period - spent;
        if (!feed) {
            if (environment.wait_for_stop(wait)) {
                return stop();
            }
            continue;
        }
        // With the feed, wait in short steps and keep its queue drained.
        for (milliseconds left = wait;;) {
            const milliseconds step = std::min(left, milliseconds{250});
            if (environment.wait_for_stop(step)) {
                return stop();
            }
            drain_feed(true);
            left -= step;
            if (left <= milliseconds{0}) {
                break;
            }
        }
    }
}

}  // namespace

int run_risk_dashboard_cli(std::span<const std::string_view> args,
                           RiskEnvironment& environment) noexcept
{
    try {
        return run_cli(args, environment);
    } catch (...) {
        environment.err("risk refused: error=OUT_OF_MEMORY");
        return risk_exit_setup_failed;
    }
}

}  // namespace live_transport
