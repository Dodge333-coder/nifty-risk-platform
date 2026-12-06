// Offline Symphony XTS v2 Socket.IO translation layer (TPLAT-062; ADR-0004
// E1-E3, E5, E6). See xts_socketio_translator.hpp. This file holds a strict
// JSON reader and the translator. The reader is a copy of the REST layer's
// (TPLAT-062 Gate 0 B3: neither adapter links the other). It contains no
// string literals: every wire name and value comes from the cited constants in
// the header, so none can be added here without a citation
// (xts_socketio_translator_test checks this). No I/O, no clock reads except
// through the injected clock, no assert.

#include <trading_platform/adapters/socketio_transport_port.hpp>
#include <trading_platform/adapters/xts_socketio_translator.hpp>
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
namespace w = xts_stream_wire;
using Error = XtsSocketIoError;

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
        if (depth > socketio_json_max_depth) {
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
        if (depth > socketio_json_max_depth) {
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
// Field readers
// ---------------------------------------------------------------------------

XtsSocketIoResult<const Json*> field(const Json& object, std::string_view name, Json::Kind kind)
{
    const Json* m = object.member(name);
    if (m == nullptr) {
        return Error::FIELD_MISSING;
    }
    if (m->kind != kind) {
        return Error::FIELD_TYPE_MISMATCH;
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

XtsSocketIoResult<std::uint64_t> unsigned_field(const Json& object, std::string_view name)
{
    const auto f = field(object, name, Json::Kind::NUMBER);
    if (!f.has_value()) {
        return f.error();
    }
    const auto n = unsigned_of(*f.value());
    if (!n) {
        return Error::FIELD_VALUE_INVALID;
    }
    return *n;
}

XtsSocketIoResult<d::Quantity> quantity_field(const Json& object, std::string_view name)
{
    const auto n = unsigned_field(object, name);
    if (!n.has_value()) {
        return n.error();
    }
    if (n.value() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return Error::FIELD_VALUE_INVALID;
    }
    return d::Quantity{static_cast<std::int64_t>(n.value())};
}

// A positive price, exact to four decimal places, written as a JSON number
// or as a string holding one (no exponent; nothing rounded).
XtsSocketIoResult<d::Price> price_field(const Json& object, std::string_view name)
{
    const Json* m = object.member(name);
    if (m == nullptr) {
        return Error::FIELD_MISSING;
    }
    if (m->kind != Json::Kind::NUMBER && m->kind != Json::Kind::STRING) {
        return Error::FIELD_TYPE_MISMATCH;
    }
    const auto p = d::Price::parse(m->text);
    if (!p || p->units() <= 0) {
        return Error::FIELD_VALUE_INVALID;
    }
    return *p;
}

// Canonical decimal text of a positive venue order ID, written as a JSON
// integer (before change log 1.160) or as a JSON string of decimal digits with
// no sign, no leading zero, and no other character (1.160 and later). Both
// forms of one value give the same text.
XtsSocketIoResult<d::ExternalOrderId> app_order_id_field(const Json& object)
{
    const Json* m = object.member(w::app_order_id);
    if (m == nullptr) {
        return Error::FIELD_MISSING;
    }
    std::optional<std::uint64_t> n;
    if (m->kind == Json::Kind::NUMBER) {
        n = unsigned_of(*m);
    } else if (m->kind == Json::Kind::STRING) {
        if (!m->text.empty() && m->text.front() != '0') {
            n = decimal_of(m->text);
        }
    } else {
        return Error::FIELD_TYPE_MISMATCH;
    }
    if (!n || *n == 0) {
        return Error::FIELD_VALUE_INVALID;
    }
    const auto id = d::ExternalOrderId::create(std::to_string(*n));
    if (!id) {
        return Error::FIELD_VALUE_INVALID;
    }
    return *id;
}

// The venue fill identifier, exactly as the venue wrote it (ADR-0004 E6): the
// decoded JSON string, never trimmed, truncated, or rewritten.
XtsSocketIoResult<d::VenueFillId> fill_id_field(const Json& object)
{
    const auto f = field(object, w::execution_id, Json::Kind::STRING);
    if (!f.has_value()) {
        return f.error();
    }
    const auto id = d::VenueFillId::create(f.value()->text);
    if (!id) {
        return Error::FILL_ID_INVALID;
    }
    return *id;
}

const XtsStreamStatusMapping* status_mapping(std::string_view status) noexcept
{
    for (const XtsStreamStatusMapping& m : xts_stream_statuses) {
        if (m.wire == status) {
            return &m;
        }
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// Configuration checks
// ---------------------------------------------------------------------------

bool printable_name(std::string_view s) noexcept
{
    if (s.empty() || s.size() > max_socketio_name_size) {
        return false;
    }
    for (const char c : s) {
        if (c < '!' || c > '~') {
            return false;
        }
    }
    return true;
}

bool is_alnum(char c) noexcept
{
    return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool valid_prefix(std::string_view s) noexcept
{
    if (s.empty() || s.size() > max_socketio_prefix_size) {
        return false;
    }
    for (const char c : s) {
        if (!is_alnum(c)) {
            return false;
        }
    }
    return true;
}

std::optional<Error> config_error(const XtsSocketIoConfig& c) noexcept
{
    if (!printable_name(c.namespace_name)) {
        return Error::CONFIG_NAMESPACE_INVALID;
    }
    if (!printable_name(c.order_event) || !printable_name(c.trade_event) ||
        c.order_event == c.trade_event) {
        return Error::CONFIG_EVENT_NAME_INVALID;
    }
    if (!valid_prefix(c.order_identifier_prefix)) {
        return Error::CONFIG_PREFIX_INVALID;
    }
    if (!c.producer.is_valid() || !c.first_sequence.is_valid()) {
        return Error::CONFIG_IDENTITY_INVALID;
    }
    if (c.heartbeat_timeout.nanoseconds() <= 0) {
        return Error::CONFIG_HEARTBEAT_INVALID;
    }
    if (c.max_payload_bytes == 0 || c.max_payload_bytes > max_socketio_payload_limit) {
        return Error::CONFIG_PAYLOAD_LIMIT_INVALID;
    }
    if (!c.venue_clock_offset || c.venue_clock_offset->nanoseconds() > max_venue_clock_offset_ns ||
        c.venue_clock_offset->nanoseconds() < -max_venue_clock_offset_ns) {
        return Error::CONFIG_CLOCK_OFFSET_INVALID;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Venue times (TPLAT-087)
// ---------------------------------------------------------------------------

constexpr std::int64_t ns_per_second = 1'000'000'000;
constexpr std::int64_t ns_per_milli = 1'000'000;
constexpr std::int64_t seconds_per_day = 86'400;
constexpr std::int64_t first_venue_year = 1970;
constexpr std::int64_t last_venue_year = 2261;
constexpr std::size_t day_first_size = 23;   // DD-MM-YYYY HH:MM:SS.mmm
constexpr std::size_t iso_local_size = 19;   // YYYY-MM-DDTHH:MM:SS
constexpr std::size_t iso_offset_size = 25;  // YYYY-MM-DDTHH:MM:SS+HH:MM

// The value of `width` decimal digits at `pos`, or nullopt.
std::optional<std::int64_t> digits_at(std::string_view text, std::size_t pos,
                                      std::size_t width) noexcept
{
    if (pos > text.size() || text.size() - pos < width) {
        return std::nullopt;
    }
    std::int64_t n = 0;
    for (std::size_t i = pos; i < pos + width; ++i) {
        if (!is_digit(text[i])) {
            return std::nullopt;
        }
        n = n * 10 + (text[i] - '0');
    }
    return n;
}

bool leap_year(std::int64_t y) noexcept { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

std::int64_t days_in_month(std::int64_t y, std::int64_t m) noexcept
{
    switch (m) {
    case 2:
        return leap_year(y) ? 29 : 28;
    case 4:
    case 6:
    case 9:
    case 11:
        return 30;
    default:
        return 31;
    }
}

// Days from 1970-01-01 to the proleptic Gregorian date (valid y, m, d).
std::int64_t days_from_civil(std::int64_t y, std::int64_t m, std::int64_t d) noexcept
{
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const std::int64_t yoe = y - era * 400;
    const std::int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146'097 + doe - 719'468;
}

struct WallClock {
    std::int64_t year;
    std::int64_t month;
    std::int64_t day;
    std::int64_t hour;
    std::int64_t minute;
    std::int64_t second;
    std::int64_t milli;
};

bool offset_in_range(std::int64_t offset_ns) noexcept
{
    return offset_ns <= max_venue_clock_offset_ns && offset_ns >= -max_venue_clock_offset_ns;
}

// UTC nanoseconds of a calendar-checked wall-clock time at `offset_ns`.
std::optional<d::Timestamp> utc_of(const WallClock& t, std::int64_t offset_ns) noexcept
{
    if (t.year < first_venue_year || t.year > last_venue_year || t.month < 1 || t.month > 12 ||
        t.day < 1 || t.day > days_in_month(t.year, t.month) || t.hour > 23 || t.minute > 59 ||
        t.second > 59) {
        return std::nullopt;
    }
    const std::int64_t seconds = days_from_civil(t.year, t.month, t.day) * seconds_per_day +
                                 t.hour * 3'600 + t.minute * 60 + t.second;
    const auto wall = d::detail::checked_mul(seconds, ns_per_second);
    if (!wall) {
        return std::nullopt;
    }
    const auto with_milli = d::detail::checked_add(*wall, t.milli * ns_per_milli);
    if (!with_milli) {
        return std::nullopt;
    }
    const auto utc = d::detail::checked_sub(*with_milli, offset_ns);
    if (!utc || *utc < 0) {
        return std::nullopt;
    }
    return d::Timestamp{*utc};
}

// HH:MM:SS at `pos`, or false.
bool clock_at(std::string_view text, std::size_t pos, WallClock& t) noexcept
{
    const auto h = digits_at(text, pos, 2);
    const auto mi = digits_at(text, pos + 3, 2);
    const auto s = digits_at(text, pos + 6, 2);
    if (!h || !mi || !s || text[pos + 2] != ':' || text[pos + 5] != ':') {
        return false;
    }
    t.hour = *h;
    t.minute = *mi;
    t.second = *s;
    return true;
}

// DD-MM-YYYY HH:MM:SS.mmm
std::optional<d::Timestamp> day_first(std::string_view text, std::int64_t offset_ns) noexcept
{
    WallClock t{};
    const auto dd = digits_at(text, 0, 2);
    const auto mm = digits_at(text, 3, 2);
    const auto yyyy = digits_at(text, 6, 4);
    const auto ms = digits_at(text, 20, 3);
    if (!dd || !mm || !yyyy || !ms || text[2] != '-' || text[5] != '-' || text[10] != ' ' ||
        text[19] != '.' || !clock_at(text, 11, t)) {
        return std::nullopt;
    }
    t.year = *yyyy;
    t.month = *mm;
    t.day = *dd;
    t.milli = *ms;
    return utc_of(t, offset_ns);
}

// YYYY-MM-DDTHH:MM:SS, optionally followed by +HH:MM or -HH:MM.
std::optional<d::Timestamp> iso(std::string_view text, std::int64_t offset_ns) noexcept
{
    WallClock t{};
    const auto yyyy = digits_at(text, 0, 4);
    const auto mm = digits_at(text, 5, 2);
    const auto dd = digits_at(text, 8, 2);
    if (!yyyy || !mm || !dd || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        !clock_at(text, 11, t)) {
        return std::nullopt;
    }
    t.year = *yyyy;
    t.month = *mm;
    t.day = *dd;
    t.milli = 0;
    if (text.size() == iso_offset_size) {
        const char sign = text[19];
        const auto oh = digits_at(text, 20, 2);
        const auto om = digits_at(text, 23, 2);
        if ((sign != '+' && sign != '-') || !oh || !om || text[22] != ':' || *om > 59) {
            return std::nullopt;
        }
        const std::int64_t magnitude = (*oh * 3'600 + *om * 60) * ns_per_second;
        offset_ns = sign == '+' ? magnitude : -magnitude;
        if (!offset_in_range(offset_ns)) {
            return std::nullopt;
        }
    }
    return utc_of(t, offset_ns);
}

// One optional venue-time member of an emitted event, counted.
std::optional<d::Timestamp> venue_time_member(const Json& root, std::string_view name,
                                              d::Duration offset, VenueTimeCounts& counts) noexcept
{
    const auto bump = [](std::uint64_t& n) {
        if (n != std::numeric_limits<std::uint64_t>::max()) {
            ++n;
        }
    };
    const Json* m = root.member(name);
    if (m == nullptr) {
        bump(counts.missing);
        return std::nullopt;
    }
    if (m->kind != Json::Kind::STRING) {
        bump(counts.unreadable);
        return std::nullopt;
    }
    const auto t = parse_xts_venue_time(m->text, offset);
    bump(t ? counts.read : counts.unreadable);
    return t;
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

FrameTranslation no_event(std::optional<d::OrderId> client_order_id, d::Timestamp now)
{
    return FrameTranslation{FrameOutcome::NO_EVENT, std::nullopt, client_order_id,
                            std::nullopt,           std::nullopt, now};
}

FrameTranslation unknown(d::OrderId client_order_id, Error fault, d::Timestamp now)
{
    return FrameTranslation{
        FrameOutcome::OUTCOME_UNKNOWN, std::nullopt, client_order_id, fault, std::nullopt, now};
}

}  // namespace

// ---------------------------------------------------------------------------
// Venue times and the fill-lag report (TPLAT-087)
// ---------------------------------------------------------------------------

std::optional<domain::Timestamp> parse_xts_venue_time(std::string_view text,
                                                      domain::Duration venue_offset) noexcept
{
    if (!offset_in_range(venue_offset.nanoseconds())) {
        return std::nullopt;
    }
    if (text.size() == day_first_size) {
        return day_first(text, venue_offset.nanoseconds());
    }
    if (text.size() == iso_local_size || text.size() == iso_offset_size) {
        return iso(text, venue_offset.nanoseconds());
    }
    return std::nullopt;
}

FillLagAssessment assess_fill_lag(std::optional<domain::Timestamp> last_execution_time,
                                  domain::Timestamp receive_time,
                                  const FillLagThresholds& thresholds) noexcept
{
    if (!last_execution_time) {
        return FillLagAssessment{FillLagVerdict::NO_VENUE_TIME, std::nullopt};
    }
    const auto lag = receive_time.checked_since(*last_execution_time);
    if (!lag) {
        return FillLagAssessment{FillLagVerdict::CLOCK_SKEW, std::nullopt};
    }
    if (lag->nanoseconds() < -thresholds.max_negative().nanoseconds()) {
        return FillLagAssessment{FillLagVerdict::CLOCK_SKEW, lag};
    }
    if (*lag > thresholds.breach()) {
        return FillLagAssessment{FillLagVerdict::BREACH, lag};
    }
    if (*lag > thresholds.warn()) {
        return FillLagAssessment{FillLagVerdict::WARN, lag};
    }
    return FillLagAssessment{FillLagVerdict::OK, lag};
}

void FillLagSummary::add(const FillLagAssessment& assessment) noexcept
{
    const auto index = static_cast<std::size_t>(assessment.verdict);
    if (index >= counts.size()) {
        return;
    }
    if (counts[index] != std::numeric_limits<std::uint64_t>::max()) {
        ++counts[index];
    }
    const bool measured = assessment.verdict == FillLagVerdict::OK ||
                          assessment.verdict == FillLagVerdict::WARN ||
                          assessment.verdict == FillLagVerdict::BREACH;
    if (!measured || !assessment.lag) {
        return;
    }
    if (lag_samples != std::numeric_limits<std::uint64_t>::max()) {
        ++lag_samples;
    }
    if (!max_lag || *assessment.lag > *max_lag) {
        max_lag = assessment.lag;
    }
    if (!lag_sum_saturated) {
        const auto sum = domain::detail::checked_add(lag_sum_ns, assessment.lag->nanoseconds());
        if (sum) {
            lag_sum_ns = *sum;
        } else {
            lag_sum_saturated = true;
        }
    }
}

// ---------------------------------------------------------------------------
// Translator
// ---------------------------------------------------------------------------

XtsSocketIoResult<XtsSocketIoTranslator>
XtsSocketIoTranslator::create(XtsSocketIoConfig config, const domain::Clock& clock) noexcept
{
    if (const auto error = config_error(config)) {
        return *error;
    }
    return XtsSocketIoTranslator{std::move(config), clock};
}

XtsSocketIoResult<domain::Timestamp> XtsSocketIoTranslator::observe() noexcept
{
    if (failed_) {
        return Error::TRANSLATOR_FAILED;
    }
    const domain::Timestamp now = clock_->now();
    if (last_reading_ && now < *last_reading_) {
        failed_ = true;
        return Error::CLOCK_REGRESSION;
    }
    last_reading_ = now;
    return now;
}

FrameTranslation XtsSocketIoTranslator::gap(Error reason,
                                            std::optional<domain::Timestamp> at) noexcept
{
    connected_ = false;
    last_alive_.reset();
    return FrameTranslation{FrameOutcome::GAP_RECONCILIATION_REQUIRED,
                            std::nullopt,
                            std::nullopt,
                            std::nullopt,
                            StreamSignal{SignalType::GAP_RECONCILIATION_REQUIRED, reason},
                            at};
}

FrameTranslation XtsSocketIoTranslator::latch(Error reason,
                                              std::optional<domain::Timestamp> at) noexcept
{
    failed_ = true;
    return gap(reason, at);
}

bool XtsSocketIoTranslator::heartbeat_expired(domain::Timestamp now) const noexcept
{
    if (!last_alive_) {
        return true;
    }
    const auto silence = now.checked_since(*last_alive_);
    return !silence || *silence > config_.heartbeat_timeout;
}

std::optional<domain::OrderId>
XtsSocketIoTranslator::client_order_id_of(std::string_view identifier) const noexcept
{
    const std::string_view prefix = config_.order_identifier_prefix;
    if (!identifier.starts_with(prefix)) {
        return std::nullopt;
    }
    const std::string_view digits = identifier.substr(prefix.size());
    // Canonical decimal only: the derivation never writes a leading zero.
    if (!all_digits(digits) || digits.size() > socketio_order_id_max_digits ||
        digits.front() == '0') {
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

XtsSocketIoResult<SocketIoSubscription>
XtsSocketIoTranslator::subscription(const XtsSocketIoSessionToken& session) const noexcept
{
    if (failed_) {
        return Error::TRANSLATOR_FAILED;
    }
    try {
        return SocketIoSubscription{
            config_.namespace_name,
            {config_.order_event, config_.trade_event},
            {SocketIoParameter{std::string{w::token_parameter}, session.value_}}};
    } catch (...) {
        return Error::RESOURCE_EXHAUSTED;
    }
}

FrameTranslation
XtsSocketIoTranslator::emit(domain::OrderId client_order_id, domain::ExternalOrderId app_order_id,
                            domain::OrderEventType type, domain::Quantity fill_quantity,
                            std::optional<domain::Price> fill_price,
                            std::optional<domain::VenueFillId> venue_fill_id, domain::Timestamp now)
{
    if (!next_sequence_) {
        return latch(Error::SEQUENCE_EXHAUSTED, now);
    }
    const domain::SequenceNumber sequence = *next_sequence_;
    auto header = domain::ContractHeader::create(domain::ContractId{sequence.value()},
                                                 config_.producer, sequence, now);
    if (!header.has_value()) {
        return latch(Error::CONTRACT_REJECTED, now);
    }
    auto event =
        domain::OrderEvent::create(std::move(header.value()), client_order_id, app_order_id, type,
                                   fill_quantity, fill_price, now, venue_fill_id);
    if (!event.has_value()) {
        return latch(Error::CONTRACT_REJECTED, now);
    }
    next_sequence_ = sequence.next();
    return FrameTranslation{FrameOutcome::ORDER_EVENT,
                            std::move(event.value()),
                            client_order_id,
                            std::nullopt,
                            std::nullopt,
                            now};
}

FrameTranslation XtsSocketIoTranslator::translate_event(const SocketIoFrame& frame,
                                                        domain::Timestamp now)
{
    const bool is_order = frame.event_name == config_.order_event;
    const bool is_trade = frame.event_name == config_.trade_event;
    if (!is_order && !is_trade) {
        return gap(Error::EVENT_UNKNOWN, now);
    }
    if (frame.payload.size() > config_.max_payload_bytes) {
        return gap(Error::PAYLOAD_TOO_LARGE, now);
    }
    Json root;
    if (!valid_utf8(frame.payload) || !JsonReader{frame.payload}.read(root) ||
        root.kind != Json::Kind::OBJECT) {
        return gap(Error::PAYLOAD_MALFORMED, now);
    }

    // Until the frame names a platform order, a failure is a stream gap.
    const auto identifier = field(root, w::order_unique_identifier, Json::Kind::STRING);
    if (!identifier.has_value()) {
        return gap(identifier.error(), now);
    }
    const auto client_order_id = client_order_id_of(identifier.value()->text);
    if (!client_order_id) {
        return gap(Error::FOREIGN_ORDER, now);
    }

    // From here a failure concerns this order only.
    const auto app_order_id = app_order_id_field(root);
    if (!app_order_id.has_value()) {
        return unknown(*client_order_id, app_order_id.error(), now);
    }

    if (is_order) {
        const auto status = field(root, w::order_status, Json::Kind::STRING);
        if (!status.has_value()) {
            return unknown(*client_order_id, status.error(), now);
        }
        const XtsStreamStatusMapping* mapping = status_mapping(status.value()->text);
        if (mapping == nullptr) {
            return unknown(*client_order_id, Error::STATUS_UNKNOWN, now);
        }
        if (!mapping->emits_event) {
            return no_event(client_order_id, now);
        }
        FrameTranslation out = emit(*client_order_id, app_order_id.value(), mapping->event,
                                    domain::Quantity{0}, std::nullopt, std::nullopt, now);
        if (out.outcome == FrameOutcome::ORDER_EVENT) {
            out.exchange_time = venue_time_member(root, w::exchange_transact_time,
                                                  *config_.venue_clock_offset, venue_time_counts_);
        }
        return out;
    }

    const auto fill_id = fill_id_field(root);
    if (!fill_id.has_value()) {
        return unknown(*client_order_id, fill_id.error(), now);
    }
    const auto last = quantity_field(root, w::last_traded_quantity);
    if (!last.has_value()) {
        return unknown(*client_order_id, last.error(), now);
    }
    const auto price = price_field(root, w::last_traded_price);
    if (!price.has_value()) {
        return unknown(*client_order_id, price.error(), now);
    }
    const auto cumulative = quantity_field(root, w::cumulative_quantity);
    if (!cumulative.has_value()) {
        return unknown(*client_order_id, cumulative.error(), now);
    }
    const auto ordered = quantity_field(root, w::order_quantity);
    if (!ordered.has_value()) {
        return unknown(*client_order_id, ordered.error(), now);
    }
    if (!last.value().is_positive() || !ordered.value().is_positive() ||
        cumulative.value() < last.value() || cumulative.value() > ordered.value()) {
        return unknown(*client_order_id, Error::TRADE_INCONSISTENT, now);
    }
    const domain::OrderEventType type = cumulative.value() == ordered.value()
                                            ? domain::OrderEventType::FULL_FILL
                                            : domain::OrderEventType::PARTIAL_FILL;
    FrameTranslation out = emit(*client_order_id, app_order_id.value(), type, last.value(),
                                price.value(), fill_id.value(), now);
    if (out.outcome == FrameOutcome::ORDER_EVENT) {
        out.exchange_time = venue_time_member(root, w::exchange_transact_time,
                                              *config_.venue_clock_offset, venue_time_counts_);
        out.last_execution_time = venue_time_member(
            root, w::last_execution_transact_time, *config_.venue_clock_offset, venue_time_counts_);
    }
    return out;
}

FrameTranslation XtsSocketIoTranslator::translate(const SocketIoFrame& frame) noexcept
{
    const auto now = observe();
    if (!now.has_value()) {
        return gap(now.error(), std::nullopt);
    }
    switch (frame.kind) {
    case SocketIoFrameKind::CONNECTED: {
        const bool was_connected = connected_;
        connected_ = true;
        last_alive_ = now.value();
        if (was_connected) {
            // A new connection without a reported loss: events may have been
            // missed in between. The new connection itself is open.
            return FrameTranslation{
                FrameOutcome::GAP_RECONCILIATION_REQUIRED,
                std::nullopt,
                std::nullopt,
                std::nullopt,
                StreamSignal{SignalType::GAP_RECONCILIATION_REQUIRED, Error::RECONNECTED},
                now.value()};
        }
        return no_event(std::nullopt, now.value());
    }
    case SocketIoFrameKind::DISCONNECTED:
        return gap(Error::DISCONNECTED, now.value());
    case SocketIoFrameKind::EVENT:
    case SocketIoFrameKind::HEARTBEAT:
        break;
    default:
        return gap(Error::FRAME_KIND_INVALID, now.value());
    }
    if (!connected_) {
        return gap(Error::NOT_CONNECTED, now.value());
    }
    if (heartbeat_expired(now.value())) {
        return gap(Error::HEARTBEAT_TIMEOUT, now.value());
    }
    last_alive_ = now.value();
    if (frame.kind == SocketIoFrameKind::HEARTBEAT) {
        return no_event(std::nullopt, now.value());
    }
    try {
        return translate_event(frame, now.value());
    } catch (...) {
        return gap(Error::RESOURCE_EXHAUSTED, now.value());
    }
}

FrameTranslation XtsSocketIoTranslator::check_liveness() noexcept
{
    const auto now = observe();
    if (!now.has_value()) {
        return gap(now.error(), std::nullopt);
    }
    if (!connected_) {
        return gap(Error::NOT_CONNECTED, now.value());
    }
    if (heartbeat_expired(now.value())) {
        return gap(Error::HEARTBEAT_TIMEOUT, now.value());
    }
    return no_event(std::nullopt, now.value());
}

}  // namespace trading_platform::adapters
