// Risk-config loader and validator (TPLAT-021). See
// include/trading_platform/rms/config_loader.hpp for the format and the rules.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/rms/risk_config.hpp>
#include <trading_platform/rms/risk_engine.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace trading_platform::rms {

namespace d = domain;
using Error = ConfigLoadError;

namespace {

ConfigLoadFailure fail(Error error, std::uint32_t line = 0,
                       std::optional<ConfigKey> key = std::nullopt) noexcept
{
    return ConfigLoadFailure{error, line, key};
}

constexpr std::size_t index_of(ConfigKey key) noexcept { return static_cast<std::size_t>(key); }

static_assert(all_config_keys.size() == 27);
static_assert(index_of(all_config_keys.back()) == all_config_keys.size() - 1);

// ---------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

bool is_key_char(char c) noexcept { return (c >= 'a' && c <= 'z') || is_digit(c) || c == '_'; }

std::optional<ConfigKey> key_from_text(std::string_view text) noexcept
{
    for (const ConfigKey key : all_config_keys) {
        if (config_key_text(key) == text) {
            return key;
        }
    }
    return std::nullopt;
}

enum class NumberStatus : std::uint8_t { OK, MALFORMED, TOO_LARGE };

struct Number {
    NumberStatus status;
    std::uint64_t value;
};

// Unsigned decimal digits, no sign, no leading zeros, at most `max`.
Number parse_unsigned(std::string_view text, std::uint64_t max) noexcept
{
    if (text.empty() || (text.size() > 1 && text.front() == '0')) {
        return Number{NumberStatus::MALFORMED, 0};
    }
    std::uint64_t value = 0;
    bool too_large = false;
    for (const char c : text) {
        if (!is_digit(c)) {
            return Number{NumberStatus::MALFORMED, 0};
        }
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (too_large || value > (max - digit) / 10u) {
            too_large = true;
        } else {
            value = value * 10u + digit;
        }
    }
    return Number{too_large ? NumberStatus::TOO_LARGE : NumberStatus::OK, value};
}

// A list item: an unsigned value that fits in `max`.
std::optional<std::uint64_t> parse_item(std::string_view text, std::uint64_t max) noexcept
{
    const Number n = parse_unsigned(text, max);
    if (n.status != NumberStatus::OK) {
        return std::nullopt;
    }
    return n.value;
}

std::optional<d::ReachableTradingState> parse_state(std::string_view text) noexcept
{
    for (const d::ReachableTradingState s : d::all_reachable_trading_states) {
        if (d::to_string(d::to_global(s)) == text) {
            return s;
        }
    }
    return std::nullopt;
}

std::optional<d::OrderType> parse_order_type(std::string_view text) noexcept
{
    for (const d::OrderType t : d::all_order_types) {
        if (d::to_string(t) == text) {
            return t;
        }
    }
    return std::nullopt;
}

std::optional<LossBreachPolicy> parse_policy(std::string_view text) noexcept
{
    for (const LossBreachPolicy p : {LossBreachPolicy::HALT, LossBreachPolicy::REDUCE_ONLY}) {
        if (to_string(p) == text) {
            return p;
        }
    }
    return std::nullopt;
}

// 64 lower-case hex digits.
std::optional<d::Sha256Digest> parse_digest(std::string_view text) noexcept
{
    if (text.size() != 2 * d::Sha256Digest::size) {
        return std::nullopt;
    }
    const auto nibble = [](char c) -> int {
        if (is_digit(c)) {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        return -1;
    };
    d::Sha256Digest::Bytes bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const int hi = nibble(text[2 * i]);
        const int lo = nibble(text[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }
        bytes[i] = static_cast<std::uint8_t>(hi * 16 + lo);
    }
    return d::Sha256Digest{bytes};
}

// `[]` or `[a, b, c]`; nullopt if malformed, an item fails, or an item repeats.
template <typename T, typename Item>
std::optional<std::vector<T>> parse_list(std::string_view text, Item item)
{
    if (text.size() < 2 || text.front() != '[' || text.back() != ']') {
        return std::nullopt;
    }
    text = text.substr(1, text.size() - 2);
    std::vector<T> items;
    if (text.empty()) {
        return items;
    }
    for (;;) {
        const std::size_t separator = text.find(", ");
        const std::optional<T> value = item(text.substr(0, separator));
        if (!value || std::find(items.begin(), items.end(), *value) != items.end()) {
            return std::nullopt;
        }
        items.push_back(*value);
        if (separator == std::string_view::npos) {
            return items;
        }
        text.remove_prefix(separator + 2);
    }
}

// Days from 1970-01-01 to the given proleptic Gregorian date (civil calendar
// algorithm; exact for every year used here).
std::int64_t days_from_civil(std::int64_t y, std::int64_t m, std::int64_t day) noexcept
{
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const std::int64_t yoe = y - era * 400;
    const std::int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146'097 + doe - 719'468;
}

struct ParsedTime {
    NumberStatus status;
    d::Timestamp value;
};

// `YYYY-MM-DDTHH:MM:SSZ`. TOO_LARGE if the instant does not fit in a
// Timestamp (after 2262-04-11).
ParsedTime parse_utc(std::string_view text) noexcept
{
    const ParsedTime malformed{NumberStatus::MALFORMED, d::Timestamp{0}};
    constexpr std::string_view shape = "DDDD-DD-DDTDD:DD:DDZ";
    if (text.size() != shape.size()) {
        return malformed;
    }
    for (std::size_t i = 0; i < shape.size(); ++i) {
        if (shape[i] == 'D' ? !is_digit(text[i]) : text[i] != shape[i]) {
            return malformed;
        }
    }
    const auto num = [&](std::size_t pos, std::size_t len) {
        std::int64_t v = 0;
        for (std::size_t i = pos; i < pos + len; ++i) {
            v = v * 10 + (text[i] - '0');
        }
        return v;
    };
    const std::int64_t year = num(0, 4);
    const std::int64_t month = num(5, 2);
    const std::int64_t day = num(8, 2);
    const std::int64_t hour = num(11, 2);
    const std::int64_t minute = num(14, 2);
    const std::int64_t second = num(17, 2);
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    constexpr std::array<std::int64_t, 12> month_days{31, 28, 31, 30, 31, 30,
                                                      31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) {
        return malformed;
    }
    const std::int64_t days_in_month =
        month_days[static_cast<std::size_t>(month - 1)] + (month == 2 && leap ? 1 : 0);
    if (day < 1 || day > days_in_month || hour > 23 || minute > 59 || second > 59) {
        return malformed;
    }
    // At most about 3.2e11 seconds in magnitude: no overflow before the
    // conversion to nanoseconds.
    const std::int64_t seconds =
        days_from_civil(year, month, day) * 86'400 + hour * 3'600 + minute * 60 + second;
    const auto ns = d::detail::checked_mul(seconds, 1'000'000'000);
    if (!ns) {
        return ParsedTime{NumberStatus::TOO_LARGE, d::Timestamp{0}};
    }
    return ParsedTime{NumberStatus::OK, d::Timestamp{*ns}};
}

// Stores one value in its field. The key is known and seen for the first time.
std::optional<ConfigLoadFailure> assign(RiskConfig& c, ConfigKey key, std::string_view value,
                                        std::uint32_t line)
{
    const ConfigLoadFailure malformed = fail(Error::MALFORMED_VALUE, line, key);
    const ConfigLoadFailure out_of_range = fail(Error::OUT_OF_RANGE, line, key);
    constexpr auto u32_max = std::uint64_t{std::numeric_limits<std::uint32_t>::max()};
    constexpr auto u64_max = std::numeric_limits<std::uint64_t>::max();
    constexpr auto i64_max = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

    // Parses an unsigned number no larger than `max` into `field`.
    const auto number = [&](std::uint64_t max, auto&& store) -> std::optional<ConfigLoadFailure> {
        const Number n = parse_unsigned(value, max);
        if (n.status == NumberStatus::MALFORMED) {
            return malformed;
        }
        if (n.status == NumberStatus::TOO_LARGE) {
            return out_of_range;
        }
        return store(n.value);
    };
    const auto u32 = [&](std::optional<std::uint32_t>& field) {
        return number(u32_max, [&](std::uint64_t v) -> std::optional<ConfigLoadFailure> {
            field = static_cast<std::uint32_t>(v);
            return std::nullopt;
        });
    };
    const auto quantity = [&](std::optional<d::Quantity>& field) {
        return number(i64_max, [&](std::uint64_t v) -> std::optional<ConfigLoadFailure> {
            field = d::Quantity{static_cast<std::int64_t>(v)};
            return std::nullopt;
        });
    };
    const auto milliseconds = [&](std::optional<d::Duration>& field) {
        return number(i64_max, [&](std::uint64_t v) -> std::optional<ConfigLoadFailure> {
            const auto ns = d::detail::checked_mul(static_cast<std::int64_t>(v), 1'000'000);
            if (!ns) {
                return out_of_range;
            }
            field = d::Duration{*ns};
            return std::nullopt;
        });
    };
    const auto money = [&](std::optional<d::Money>& field) -> std::optional<ConfigLoadFailure> {
        field = d::Money::parse(value);
        return field ? std::nullopt : std::optional<ConfigLoadFailure>{malformed};
    };
    // Sets `field` from an optional value; malformed if empty.
    const auto set = [&](auto& field, auto parsed) -> std::optional<ConfigLoadFailure> {
        if (!parsed) {
            return malformed;
        }
        field = std::move(*parsed);
        return std::nullopt;
    };

    switch (key) {
    case ConfigKey::SCHEMA_VERSION:
        return u32(c.schema_version);
    case ConfigKey::CONFIG_VERSION:
        return set(c.version, d::ConfigVersion::create(value));
    case ConfigKey::CHECKSUM:
        return set(c.checksum, parse_digest(value));
    case ConfigKey::MODE:
        return set(c.mode, parse_state(value));
    case ConfigKey::EFFECTIVE_FROM: {
        const ParsedTime t = parse_utc(value);
        if (t.status == NumberStatus::MALFORMED) {
            return malformed;
        }
        if (t.status == NumberStatus::TOO_LARGE) {
            return out_of_range;
        }
        c.effective_from = t.value;
        return std::nullopt;
    }
    case ConfigKey::CHANGE_RECORD_ID:
        return set(c.change_record_id, ChangeRecordId::create(value));
    case ConfigKey::ALLOWED_MODES:
        return set(c.allowed_modes, parse_list<d::ReachableTradingState>(value, parse_state));
    case ConfigKey::ALLOWED_INSTRUMENTS:
        return set(c.allowed_instruments,
                   parse_list<d::InstrumentId>(
                       value, [&](std::string_view item) -> std::optional<d::InstrumentId> {
                           const auto v = parse_item(item, u64_max);
                           return v ? std::optional<d::InstrumentId>{d::InstrumentId{*v}}
                                    : std::nullopt;
                       }));
    case ConfigKey::ALLOWED_STRATEGIES:
        return set(c.allowed_strategies,
                   parse_list<d::StrategyId>(
                       value, [&](std::string_view item) -> std::optional<d::StrategyId> {
                           const auto v = parse_item(item, u64_max);
                           return v ? std::optional<d::StrategyId>{d::StrategyId{*v}}
                                    : std::nullopt;
                       }));
    case ConfigKey::ALLOWED_ORDER_TYPES:
        return set(c.allowed_order_types, parse_list<d::OrderType>(value, parse_order_type));
    case ConfigKey::MAX_MARKET_DATA_AGE_MS:
        return milliseconds(c.max_market_data_age);
    case ConfigKey::MAX_PRICE_DEVIATION_BPS:
        return u32(c.max_price_deviation_bps);
    case ConfigKey::MIN_ORDER_QUANTITY:
        return quantity(c.min_order_quantity);
    case ConfigKey::MAX_ORDER_QUANTITY:
        return quantity(c.max_order_quantity);
    case ConfigKey::LOT_SIZE:
        return quantity(c.lot_size);
    case ConfigKey::MAX_ORDER_NOTIONAL:
        return money(c.max_order_notional);
    case ConfigKey::MAX_OPEN_ORDERS:
        return u32(c.max_open_orders);
    case ConfigKey::MAX_ORDERS_PER_WINDOW:
        return u32(c.max_orders_per_window);
    case ConfigKey::ORDER_RATE_WINDOW_MS:
        return milliseconds(c.order_rate_window);
    case ConfigKey::MAX_POSITION:
        return quantity(c.max_position);
    case ConfigKey::MAX_GROSS_EXPOSURE:
        return money(c.max_gross_exposure);
    case ConfigKey::MAX_NET_EXPOSURE:
        return money(c.max_net_exposure);
    case ConfigKey::MAX_DAILY_LOSS:
        return money(c.max_daily_loss);
    case ConfigKey::MAX_DRAWDOWN:
        return money(c.max_drawdown);
    case ConfigKey::LOSS_BREACH_POLICY:
        return set(c.loss_breach_policy, parse_policy(value));
    case ConfigKey::MIN_MARGIN_BUFFER:
        return money(c.min_margin_buffer);
    case ConfigKey::DECISION_TTL_MS:
        return milliseconds(c.decision_ttl);
    }
    return fail(Error::UNKNOWN_KEY, line);  // Unreachable for a defined key.
}

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------

using KeyLines = std::array<std::uint32_t, all_config_keys.size()>;

// Parses the whole text into `c`, recording the line of each key.
std::optional<ConfigLoadFailure> parse_text(std::string_view text, RiskConfig& c, KeyLines& lines)
{
    if (text.size() > max_config_text_bytes) {
        return fail(Error::TEXT_TOO_LARGE);
    }
    // Cannot overflow: at most max_config_text_bytes + 1 lines.
    std::uint32_t line = 1;
    for (const char ch : text) {
        const auto byte = static_cast<unsigned char>(ch);
        if (ch == '\n') {
            ++line;
        } else if (ch == '\r') {
            return fail(Error::INVALID_LINE_ENDING, line);
        } else if (byte < 0x20u || byte > 0x7Eu) {
            return fail(Error::INVALID_CHARACTER, line);
        }
    }
    if (!text.empty() && text.back() != '\n') {
        return fail(Error::INVALID_LINE_ENDING, line);
    }

    std::array<bool, all_config_keys.size()> seen{};
    std::uint32_t number = 0;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = text.find('\n', start);  // Present: the text ends with LF.
        const std::string_view current = text.substr(start, end - start);
        start = end + 1;
        ++number;
        if (current.empty() || current.front() == '#') {
            continue;
        }
        const std::size_t equals = current.find(" = ");
        if (equals == std::string_view::npos || equals == 0) {
            return fail(Error::MALFORMED_LINE, number);
        }
        const std::string_view key_text = current.substr(0, equals);
        const std::string_view value = current.substr(equals + 3);
        if (!std::all_of(key_text.begin(), key_text.end(), is_key_char) || value.empty() ||
            value.front() == ' ' || value.back() == ' ') {
            return fail(Error::MALFORMED_LINE, number);
        }
        const std::optional<ConfigKey> key = key_from_text(key_text);
        if (!key) {
            return fail(Error::UNKNOWN_KEY, number);
        }
        if (seen[index_of(*key)]) {
            return fail(Error::DUPLICATE_KEY, number, key);
        }
        seen[index_of(*key)] = true;
        lines[index_of(*key)] = number;
        if (auto failure = assign(c, *key, value, number)) {
            return failure;
        }
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

bool has_field(const RiskConfig& c, ConfigKey key) noexcept
{
    switch (key) {
    case ConfigKey::SCHEMA_VERSION:
        return c.schema_version.has_value();
    case ConfigKey::CONFIG_VERSION:
        return c.version.has_value();
    case ConfigKey::CHECKSUM:
        return c.checksum.has_value();
    case ConfigKey::MODE:
        return c.mode.has_value();
    case ConfigKey::EFFECTIVE_FROM:
        return c.effective_from.has_value();
    case ConfigKey::CHANGE_RECORD_ID:
        return c.change_record_id.has_value();
    case ConfigKey::ALLOWED_MODES:
        return c.allowed_modes.has_value();
    case ConfigKey::ALLOWED_INSTRUMENTS:
        return c.allowed_instruments.has_value();
    case ConfigKey::ALLOWED_STRATEGIES:
        return c.allowed_strategies.has_value();
    case ConfigKey::ALLOWED_ORDER_TYPES:
        return c.allowed_order_types.has_value();
    case ConfigKey::MAX_MARKET_DATA_AGE_MS:
        return c.max_market_data_age.has_value();
    case ConfigKey::MAX_PRICE_DEVIATION_BPS:
        return c.max_price_deviation_bps.has_value();
    case ConfigKey::MIN_ORDER_QUANTITY:
        return c.min_order_quantity.has_value();
    case ConfigKey::MAX_ORDER_QUANTITY:
        return c.max_order_quantity.has_value();
    case ConfigKey::LOT_SIZE:
        return c.lot_size.has_value();
    case ConfigKey::MAX_ORDER_NOTIONAL:
        return c.max_order_notional.has_value();
    case ConfigKey::MAX_OPEN_ORDERS:
        return c.max_open_orders.has_value();
    case ConfigKey::MAX_ORDERS_PER_WINDOW:
        return c.max_orders_per_window.has_value();
    case ConfigKey::ORDER_RATE_WINDOW_MS:
        return c.order_rate_window.has_value();
    case ConfigKey::MAX_POSITION:
        return c.max_position.has_value();
    case ConfigKey::MAX_GROSS_EXPOSURE:
        return c.max_gross_exposure.has_value();
    case ConfigKey::MAX_NET_EXPOSURE:
        return c.max_net_exposure.has_value();
    case ConfigKey::MAX_DAILY_LOSS:
        return c.max_daily_loss.has_value();
    case ConfigKey::MAX_DRAWDOWN:
        return c.max_drawdown.has_value();
    case ConfigKey::LOSS_BREACH_POLICY:
        return c.loss_breach_policy.has_value();
    case ConfigKey::MIN_MARGIN_BUFFER:
        return c.min_margin_buffer.has_value();
    case ConfigKey::DECISION_TTL_MS:
        return c.decision_ttl.has_value();
    }
    return false;
}

char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool equal_ignoring_case(std::string_view a, std::string_view b) noexcept
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
                                              [](char x, char y) { return lower(x) == lower(y); });
}

// The two-person rule.
std::optional<ConfigLoadFailure> check_approval(const ConfigApprovalRecord& approval) noexcept
{
    if (equal_ignoring_case(approval.author.view(), approval.approver.view())) {
        return fail(Error::SELF_APPROVAL);
    }
    return std::nullopt;
}

// Content checks after parsing (see the header comment). `lines` gives the
// text line of each key; all zero on activation.
std::optional<ConfigLoadFailure>
check_content(const RiskConfig& c, const ConfigApprovalRecord& approval, const KeyLines& lines)
{
    const auto at = [&](Error error, ConfigKey key) {
        return fail(error, lines[index_of(key)], key);
    };
    for (const ConfigKey key : all_config_keys) {
        if (!has_field(c, key)) {
            return fail(Error::MISSING_FIELD, 0, key);
        }
    }
    if (*c.schema_version != risk_config_schema_version) {
        return at(Error::UNSUPPORTED_SCHEMA_VERSION, ConfigKey::SCHEMA_VERSION);
    }
    if (*c.max_net_exposure > *c.max_gross_exposure) {
        return at(Error::HIERARCHY_VIOLATION, ConfigKey::MAX_NET_EXPOSURE);
    }
    if (*c.max_order_quantity < *c.min_order_quantity) {
        return at(Error::HIERARCHY_VIOLATION, ConfigKey::MAX_ORDER_QUANTITY);
    }
    if (*c.allowed_modes != std::vector<d::ReachableTradingState>{*c.mode}) {
        return at(Error::MODE_MISMATCH, ConfigKey::ALLOWED_MODES);
    }
    const std::optional<ConfigError> engine =
        validate_risk_config(c, d::ConfigRecord{approval.version, approval.checksum});
    if (engine) {
        switch (*engine) {
        case ConfigError::MISSING_FIELD:
            return fail(Error::MISSING_FIELD);
        case ConfigError::OUT_OF_RANGE:
            return fail(Error::OUT_OF_RANGE);
        case ConfigError::CHECKSUM_MISMATCH:
            return at(Error::CHECKSUM_MISMATCH, ConfigKey::CHECKSUM);
        case ConfigError::CHECKSUM_UNAVAILABLE:
            return at(Error::CHECKSUM_UNAVAILABLE, ConfigKey::CHECKSUM);
        case ConfigError::NOT_APPROVED:
            return *c.version == approval.version
                       ? at(Error::NOT_APPROVED, ConfigKey::CHECKSUM)
                       : at(Error::NOT_APPROVED, ConfigKey::CONFIG_VERSION);
        }
        return fail(Error::OUT_OF_RANGE);  // Unreachable for a defined ConfigError.
    }
    if (!(*c.change_record_id == approval.change_record_id)) {
        return at(Error::NOT_APPROVED, ConfigKey::CHANGE_RECORD_ID);
    }
    return std::nullopt;
}

}  // namespace

ConfigResult<LoadedRiskConfig> parse_risk_config(std::string_view text,
                                                 const ConfigApprovalRecord& approval) noexcept
{
    try {
        RiskConfig config;
        KeyLines lines{};
        if (auto failure = parse_text(text, config, lines)) {
            return *failure;
        }
        if (auto failure = check_approval(approval)) {
            return *failure;
        }
        if (auto failure = check_content(config, approval, lines)) {
            return *failure;
        }
        const d::ConfigRecord record{*config.version, *config.checksum};
        const d::Timestamp effective_from = *config.effective_from;
        return LoadedRiskConfig{std::move(config), record, approval, effective_from};
    } catch (...) {
        return fail(Error::RESOURCE_EXHAUSTED);
    }
}

ConfigResult<LoadedRiskConfig> activate_risk_config(const LoadedRiskConfig& loaded,
                                                    d::Timestamp current_time) noexcept
{
    try {
        if (auto failure = check_approval(loaded.approval)) {
            return *failure;
        }
        if (auto failure = check_content(loaded.config, loaded.approval, KeyLines{})) {
            return *failure;
        }
        const RiskConfig& c = loaded.config;
        if (!(loaded.record == d::ConfigRecord{*c.version, *c.checksum}) ||
            loaded.effective_from != *c.effective_from) {
            return fail(Error::INCONSISTENT_LOADED_CONFIG);
        }
        if (current_time < loaded.approval.approved_at) {
            return fail(Error::NOT_YET_APPROVED);
        }
        if (current_time < loaded.effective_from) {
            return fail(Error::NOT_YET_EFFECTIVE, 0, ConfigKey::EFFECTIVE_FROM);
        }
        return loaded;
    } catch (...) {
        return fail(Error::RESOURCE_EXHAUSTED);
    }
}

std::optional<d::Sha256Digest> config_text_sha256(std::string_view text) noexcept
{
    return audit::sha256(text);
}

std::optional<audit::ConfigLifecycleRecord>
config_lifecycle_record(audit::ConfigLifecycleStage stage, const d::Sha256Digest& text_sha256,
                        const ConfigApprovalRecord& approval,
                        const ConfigResult<LoadedRiskConfig>& result) noexcept
{
    try {
        audit::ConfigLifecycleRecord record{stage,
                                            audit::ConfigLifecycleOutcome::ACCEPTED,
                                            std::nullopt,
                                            std::nullopt,
                                            0,
                                            text_sha256,
                                            std::nullopt,
                                            std::nullopt,
                                            approval.version,
                                            approval.checksum,
                                            std::string{approval.change_record_id.view()},
                                            std::string{approval.author.view()},
                                            std::string{approval.approver.view()},
                                            approval.approved_at};
        if (result.has_value()) {
            record.config = result.value().record;
            record.effective_from = result.value().effective_from;
        } else {
            const ConfigLoadFailure& failure = result.failure();
            record.outcome = audit::ConfigLifecycleOutcome::REJECTED;
            record.reason = static_cast<std::uint8_t>(failure.error);
            if (failure.key) {
                record.key = static_cast<std::uint8_t>(*failure.key);
            }
            record.line = failure.line;
        }
        return record;
    } catch (...) {
        return std::nullopt;
    }
}

}  // namespace trading_platform::rms
