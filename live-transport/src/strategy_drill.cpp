#include <live_transport/strategy_drill.hpp>

#include <trading_platform/adapters/dhan_market_data_adapter.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <set>

namespace live_transport {

using std::chrono::milliseconds;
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
namespace wire = trading_platform::adapters::dhan_feed_wire;

namespace {

constexpr std::uint16_t http_ok = 200;
constexpr std::string_view canary_key_prefix = "LT_CANARY_";
// How often the feed is read while the drill waits (hold, polling sleeps).
constexpr milliseconds feed_tick{50};
// Frames read per pump; the rest wait for the next pump.
constexpr std::size_t max_frames_per_pump = 100000;
constexpr std::size_t max_drain_frames = 1024;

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

// 1..max_master_path_size printable characters (no control character).
bool is_valid_master_path(std::string_view path) noexcept
{
    if (path.empty() || path.size() > max_master_path_size) {
        return false;
    }
    for (const char c : path) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) {
            return false;
        }
    }
    return true;
}

StrategyError to_strategy_error(JsonPathError e) noexcept
{
    switch (e) {
    case JsonPathError::MALFORMED:
        return StrategyError::BODY_MALFORMED;
    case JsonPathError::TOO_DEEP:
        return StrategyError::BODY_TOO_DEEP;
    case JsonPathError::TOO_LARGE:
        return StrategyError::BODY_TOO_LARGE;
    case JsonPathError::NOT_FOUND:
        return StrategyError::FIELD_MISSING;
    case JsonPathError::WRONG_TYPE:
        return StrategyError::FIELD_TYPE_MISMATCH;
    case JsonPathError::VALUE_INVALID:
        return StrategyError::FIELD_VALUE_INVALID;
    case JsonPathError::OUT_OF_MEMORY:
        return StrategyError::OUT_OF_MEMORY;
    }
    return StrategyError::BODY_MALFORMED;
}

StrategyError to_strategy_error(TransportFailure f) noexcept
{
    return f == TransportFailure::NOT_SENT ? StrategyError::TRANSPORT_NOT_SENT
                                           : StrategyError::TRANSPORT_OUTCOME_UNKNOWN;
}

// Overwrites the body and every header value of a response this drill owns
// (see the canary drill: the object is the drill's own local).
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

// Serves the canary vocabulary's LT_CANARY_* keys from LT_STRATEGY_* keys, so
// the strategy drill shares the canary's loader and checks without reading
// any LT_CANARY_ key.
class StrategyKeySource final : public ConfigSource {
  public:
    explicit StrategyKeySource(const ConfigSource& source) noexcept : source_{source} {}

    [[nodiscard]] std::optional<std::string> get(std::string_view key) const noexcept override
    {
        if (!key.starts_with(canary_key_prefix)) {
            return std::nullopt;
        }
        try {
            std::string mapped{strategy_key_prefix};
            mapped.append(key.substr(canary_key_prefix.size()));
            return source_.get(mapped);
        } catch (...) {
            return std::nullopt;
        }
    }

  private:
    const ConfigSource& source_;
};

// A refusal from the canary loader names the LT_STRATEGY_ key it read.
ConfigError strategy_key_error(ConfigError error)
{
    if (error.key.starts_with(canary_key_prefix)) {
        std::string mapped{strategy_key_prefix};
        mapped.append(std::string_view{error.key}.substr(canary_key_prefix.size()));
        error.key = std::move(mapped);
    }
    return error;
}

std::variant<StrategyVocabulary, ConfigError> load_vocabulary(const ConfigSource& source)
{
    StrategyVocabulary v;
    auto order = load_canary_vocabulary(StrategyKeySource{source});
    if (auto* e = std::get_if<ConfigError>(&order)) {
        return strategy_key_error(std::move(*e));
    }
    v.order = std::get<CanaryVocabulary>(std::move(order));

    const std::optional<std::string> sell = source.get(key_strategy_place_side_sell_value);
    if (!sell || sell->empty()) {
        return ConfigError{ConfigErrorKind::MISSING,
                           std::string{key_strategy_place_side_sell_value}};
    }
    if (!is_protocol_identifier(*sell) || *sell == v.order.side_buy_value) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE,
                           std::string{key_strategy_place_side_sell_value}};
    }
    v.side_sell_value = *sell;

    const std::optional<std::string> segment = source.get(key_strategy_feed_segment);
    if (!segment || segment->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{key_strategy_feed_segment}};
    }
    const std::optional<std::uint64_t> code = parse_digits(*segment, 3);
    if (!code) {
        return ConfigError{ConfigErrorKind::NOT_A_NUMBER, std::string{key_strategy_feed_segment}};
    }
    if (*code > 255) {
        return ConfigError{ConfigErrorKind::OUT_OF_RANGE, std::string{key_strategy_feed_segment}};
    }
    v.feed_segment = static_cast<std::uint8_t>(*code);

    const std::optional<std::string> timeout = source.get(key_strategy_feed_timeout_ms);
    if (!timeout || timeout->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, std::string{key_strategy_feed_timeout_ms}};
    }
    const std::optional<std::uint64_t> ms = parse_digits(*timeout, 10);
    if (!ms) {
        return ConfigError{ConfigErrorKind::NOT_A_NUMBER,
                           std::string{key_strategy_feed_timeout_ms}};
    }
    if (*ms < min_strategy_feed_timeout_ms || *ms > max_strategy_feed_timeout_ms) {
        return ConfigError{ConfigErrorKind::OUT_OF_RANGE,
                           std::string{key_strategy_feed_timeout_ms}};
    }
    v.feed_timeout = milliseconds{static_cast<long long>(*ms)};
    return v;
}

// ---------------------------------------------------------------------------
// Feed packets
// ---------------------------------------------------------------------------

std::uint32_t read_u32(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    return static_cast<std::uint32_t>(b[at]) | (static_cast<std::uint32_t>(b[at + 1]) << 8) |
           (static_cast<std::uint32_t>(b[at + 2]) << 16) |
           (static_cast<std::uint32_t>(b[at + 3]) << 24);
}

std::uint16_t read_u16(std::span<const std::uint8_t> b, std::size_t at) noexcept
{
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(b[at]) |
                                      static_cast<std::uint16_t>(b[at + 1] << 8));
}

// Binary32 rupees to the nearest paisa; nullopt when not finite, not
// positive, or above the price ceiling.
std::optional<std::uint64_t> price_paise(std::uint32_t bits) noexcept
{
    const float value = std::bit_cast<float>(bits);
    if (!std::isfinite(value) || value <= 0.0F) {
        return std::nullopt;
    }
    const double paise = std::round(static_cast<double>(value) * 100.0);
    if (paise < 1.0 || paise > static_cast<double>(strategy_max_price_paise)) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(paise);
}

}  // namespace

// ---------------------------------------------------------------------------
// Envelope
// ---------------------------------------------------------------------------

StrategyEnvelope StrategyOptions::envelope() const noexcept
{
    return StrategyEnvelope{stop_paise.value_or(0), std::chrono::seconds{time_limit_s.value_or(0)},
                            slippage_ticks.value_or(0)};
}

std::optional<StrategyEnvelopeRefusal> check_strategy_envelope(const StrategyEnvelope& e) noexcept
{
    if (e.stop_paise < strategy_min_stop_paise || e.stop_paise > strategy_max_stop_paise) {
        return StrategyEnvelopeRefusal::STOP_OUT_OF_RANGE;
    }
    if (e.time_limit < std::chrono::seconds{strategy_min_time_limit_s} ||
        e.time_limit > std::chrono::seconds{strategy_max_time_limit_s}) {
        return StrategyEnvelopeRefusal::TIME_LIMIT_OUT_OF_RANGE;
    }
    if (e.slippage_ticks < strategy_min_slippage_ticks ||
        e.slippage_ticks > strategy_max_slippage_ticks) {
        return StrategyEnvelopeRefusal::SLIPPAGE_OUT_OF_RANGE;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Names
// ---------------------------------------------------------------------------

std::string_view to_string(StrategyEnvelopeRefusal v) noexcept
{
    switch (v) {
    case StrategyEnvelopeRefusal::STOP_OUT_OF_RANGE:
        return "STOP_OUT_OF_RANGE";
    case StrategyEnvelopeRefusal::TIME_LIMIT_OUT_OF_RANGE:
        return "TIME_LIMIT_OUT_OF_RANGE";
    case StrategyEnvelopeRefusal::SLIPPAGE_OUT_OF_RANGE:
        return "SLIPPAGE_OUT_OF_RANGE";
    case StrategyEnvelopeRefusal::LOT_SIZE_MISMATCH:
        return "LOT_SIZE_MISMATCH";
    case StrategyEnvelopeRefusal::TICK_INVALID:
        return "TICK_INVALID";
    case StrategyEnvelopeRefusal::TICK_MISMATCH:
        return "TICK_MISMATCH";
    case StrategyEnvelopeRefusal::INSTRUMENT_INVALID:
        return "INSTRUMENT_INVALID";
    case StrategyEnvelopeRefusal::INSTRUMENT_NOT_FOUND:
        return "INSTRUMENT_NOT_FOUND";
    }
    return "INVALID";
}

std::string_view to_string(StrategyTripCause v) noexcept
{
    switch (v) {
    case StrategyTripCause::PLACEMENT_UNCERTAIN:
        return "PLACEMENT_UNCERTAIN";
    case StrategyTripCause::ENTRY_NOT_CONFIRMED:
        return "ENTRY_NOT_CONFIRMED";
    case StrategyTripCause::PARTIAL_FILL:
        return "PARTIAL_FILL";
    case StrategyTripCause::CANCEL_FAILED:
        return "CANCEL_FAILED";
    case StrategyTripCause::CANCEL_NOT_CONFIRMED:
        return "CANCEL_NOT_CONFIRMED";
    case StrategyTripCause::ORDER_AMBIGUOUS:
        return "ORDER_AMBIGUOUS";
    case StrategyTripCause::UNEXPECTED_STATE:
        return "UNEXPECTED_STATE";
    case StrategyTripCause::FEED_LOST:
        return "FEED_LOST";
    case StrategyTripCause::FEED_STALE:
        return "FEED_STALE";
    case StrategyTripCause::EXIT_UNCERTAIN:
        return "EXIT_UNCERTAIN";
    case StrategyTripCause::EXIT_NOT_FILLED:
        return "EXIT_NOT_FILLED";
    case StrategyTripCause::EXIT_REJECTED:
        return "EXIT_REJECTED";
    }
    return "INVALID";
}

std::string_view to_string(StrategyStep v) noexcept
{
    switch (v) {
    case StrategyStep::FEED:
        return "FEED";
    case StrategyStep::SESSION:
        return "SESSION";
    case StrategyStep::ENTRY_PLACE:
        return "ENTRY_PLACE";
    case StrategyStep::ENTRY_CONFIRM:
        return "ENTRY_CONFIRM";
    case StrategyStep::ENTRY_CANCEL:
        return "ENTRY_CANCEL";
    case StrategyStep::ENTRY_CANCEL_CONFIRM:
        return "ENTRY_CANCEL_CONFIRM";
    case StrategyStep::HOLD:
        return "HOLD";
    case StrategyStep::EXIT_PLACE:
        return "EXIT_PLACE";
    case StrategyStep::EXIT_CONFIRM:
        return "EXIT_CONFIRM";
    }
    return "INVALID";
}

std::string_view to_string(StrategyError v) noexcept
{
    switch (v) {
    case StrategyError::REQUEST_COMPOSITION_FAILED:
        return "REQUEST_COMPOSITION_FAILED";
    case StrategyError::TRANSPORT_NOT_SENT:
        return "TRANSPORT_NOT_SENT";
    case StrategyError::TRANSPORT_OUTCOME_UNKNOWN:
        return "TRANSPORT_OUTCOME_UNKNOWN";
    case StrategyError::HTTP_STATUS_UNEXPECTED:
        return "HTTP_STATUS_UNEXPECTED";
    case StrategyError::BODY_MALFORMED:
        return "BODY_MALFORMED";
    case StrategyError::BODY_TOO_DEEP:
        return "BODY_TOO_DEEP";
    case StrategyError::BODY_TOO_LARGE:
        return "BODY_TOO_LARGE";
    case StrategyError::FIELD_MISSING:
        return "FIELD_MISSING";
    case StrategyError::FIELD_TYPE_MISMATCH:
        return "FIELD_TYPE_MISMATCH";
    case StrategyError::FIELD_VALUE_INVALID:
        return "FIELD_VALUE_INVALID";
    case StrategyError::PREREQUISITE_FAILED:
        return "PREREQUISITE_FAILED";
    case StrategyError::LATCH_TRIPPED:
        return "LATCH_TRIPPED";
    case StrategyError::STATE_TIMEOUT:
        return "STATE_TIMEOUT";
    case StrategyError::ORDER_REJECTED:
        return "ORDER_REJECTED";
    case StrategyError::ORDER_AMBIGUOUS:
        return "ORDER_AMBIGUOUS";
    case StrategyError::UNEXPECTED_STATE:
        return "UNEXPECTED_STATE";
    case StrategyError::ORDER_ID_UNKNOWN:
        return "ORDER_ID_UNKNOWN";
    case StrategyError::PARTIAL_FILL:
        return "PARTIAL_FILL";
    case StrategyError::FEED_NOT_STARTED:
        return "FEED_NOT_STARTED";
    case StrategyError::FEED_NOT_CONNECTED:
        return "FEED_NOT_CONNECTED";
    case StrategyError::FEED_NO_QUOTE:
        return "FEED_NO_QUOTE";
    case StrategyError::FEED_LOST:
        return "FEED_LOST";
    case StrategyError::FEED_STALE:
        return "FEED_STALE";
    case StrategyError::PRICE_INVALID:
        return "PRICE_INVALID";
    case StrategyError::OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    }
    return "INVALID";
}

std::string_view to_string(StrategyExitReason v) noexcept
{
    switch (v) {
    case StrategyExitReason::TIME_LIMIT:
        return "TIME_LIMIT";
    case StrategyExitReason::STOP_LOSS:
        return "STOP_LOSS";
    case StrategyExitReason::FEED_LOST:
        return "FEED_LOST";
    case StrategyExitReason::FEED_STALE:
        return "FEED_STALE";
    case StrategyExitReason::ENTRY_INCOMPLETE:
        return "ENTRY_INCOMPLETE";
    }
    return "INVALID";
}

std::string_view to_string(StrategyOutcome v) noexcept
{
    switch (v) {
    case StrategyOutcome::PASS:
        return "PASS";
    case StrategyOutcome::FAIL:
        return "FAIL";
    case StrategyOutcome::MANUAL_ACTION_REQUIRED:
        return "MANUAL_ACTION_REQUIRED";
    }
    return "INVALID";
}

std::string_view to_string(MasterFileError v) noexcept
{
    switch (v) {
    case MasterFileError::NOT_FOUND:
        return "NOT_FOUND";
    case MasterFileError::READ_FAILED:
        return "READ_FAILED";
    case MasterFileError::TOO_LARGE:
        return "TOO_LARGE";
    case MasterFileError::OUT_OF_MEMORY:
        return "OUT_OF_MEMORY";
    }
    return "INVALID";
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

std::optional<std::uint64_t> parse_spot_from_health_json(std::string_view text) noexcept
{
    constexpr std::string_view key = "\"current_nifty_ltp\"";
    const std::size_t pos = text.find(key);
    if (pos == std::string_view::npos) {
        return std::nullopt;
    }
    std::size_t i = pos + key.size();
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) {
        ++i;
    }
    if (i >= text.size() || text[i] != ':') {
        return std::nullopt;
    }
    ++i;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) {
        ++i;
    }
    if (i >= text.size()) {
        return std::nullopt;
    }
    const std::size_t start = i;
    while (i < text.size() && ((text[i] >= '0' && text[i] <= '9') || text[i] == '.')) {
        ++i;
    }
    const std::string_view token = text.substr(start, i - start);
    if (token.empty()) {
        return std::nullopt;
    }
    const std::size_t dot = token.find('.');
    const std::string_view whole = token.substr(0, dot);
    std::string_view frac;
    if (dot != std::string_view::npos) {
        frac = token.substr(dot + 1);
        if (frac.find('.') != std::string_view::npos) {
            return std::nullopt;
        }
    }
    const std::optional<std::uint64_t> rupees = parse_digits(whole, 7);
    if (!rupees) {
        return std::nullopt;
    }
    std::uint64_t paise = *rupees * 100;
    if (!frac.empty()) {
        for (const char c : frac) {
            if (c < '0' || c > '9') {
                return std::nullopt;
            }
        }
        if (frac.size() == 1) {
            paise += static_cast<std::uint64_t>(frac[0] - '0') * 10;
        } else if (frac.size() == 2) {
            paise += static_cast<std::uint64_t>(frac[0] - '0') * 10 +
                     static_cast<std::uint64_t>(frac[1] - '0');
        } else {
            std::uint64_t p = static_cast<std::uint64_t>(frac[0] - '0') * 10 +
                              static_cast<std::uint64_t>(frac[1] - '0');
            if (frac[2] >= '5') {
                p += 1;
            }
            paise += p;
        }
    }
    if (paise == 0 || paise > strategy_max_price_paise) {
        return std::nullopt;
    }
    return paise;
}

std::variant<StrategyOptions, DrillArgFailure>
parse_strategy_arguments(std::span<const std::string_view> args) noexcept
{
    try {
        StrategyOptions o;
        std::set<std::string, std::less<>> seen;
        const std::size_t none = args.size();
        for (std::size_t i = 0; i < args.size(); ++i) {
            const std::string_view arg = args[i];
            const auto refuse = [i](DrillArgError kind, std::string_view flag) {
                return DrillArgFailure{kind, i, flag};
            };

            if (arg == flag_execute_strategy) {
                if (o.execute) {
                    return refuse(DrillArgError::DUPLICATE, flag_execute_strategy);
                }
                o.execute = true;
                continue;
            }
            if (!arg.starts_with("--")) {
                return refuse(DrillArgError::UNKNOWN_ARGUMENT, {});
            }
            const std::size_t eq = arg.find('=');
            const std::string_view name = arg.substr(0, eq);
            if (name == flag_execute_strategy) {
                return refuse(DrillArgError::MALFORMED, flag_execute_strategy);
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
                flag_auth_id,           flag_rest_base_uri,   flag_session_path,
                flag_orders_path,       flag_place_path,      flag_cancel_path,
                flag_feed_uri,          flag_option_type,     flag_stop_loss,
                flag_time_limit_s,      flag_slippage_ticks,  flag_tick_size,
                flag_dhan_master,       flag_xts_master,      flag_spot_price,
                flag_spot_file,
                flag_xts_instrument_id, flag_dhan_security_id};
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
            } else if (flag == flag_feed_uri) {
                if (!std::holds_alternative<Endpoint>(parse_endpoint(value, Scheme::WSS))) {
                    return bad();
                }
                o.feed_uri = std::string{value};
                o.config.set(std::string{key_dhan_feed_uri}, std::string{value});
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
            } else if (flag == flag_option_type) {
                if (value == "CALL") {
                    o.option_type = OptionType::CALL;
                } else if (value == "PUT") {
                    o.option_type = OptionType::PUT;
                } else {
                    return bad();
                }
            } else if (flag == flag_time_limit_s || flag == flag_slippage_ticks) {
                const std::optional<std::uint64_t> n = parse_digits(value, 9);
                if (!n) {
                    return bad();
                }
                (flag == flag_time_limit_s ? o.time_limit_s : o.slippage_ticks) =
                    static_cast<std::uint32_t>(*n);
            } else if (flag == flag_dhan_master || flag == flag_xts_master || flag == flag_spot_file) {
                if (!is_valid_master_path(value)) {
                    return bad();
                }
                (flag == flag_dhan_master  ? o.dhan_master
                 : flag == flag_xts_master ? o.xts_master
                                           : o.spot_file) = std::string{value};
            } else if (flag == flag_xts_instrument_id || flag == flag_dhan_security_id) {
                const std::optional<std::uint64_t> n = parse_digits(value, 10);
                if (!n || *n == 0) {
                    return bad();
                }
                (flag == flag_xts_instrument_id ? o.xts_instrument_id : o.dhan_security_id) = *n;
            } else {
                const std::optional<std::uint64_t> paise = parse_price_paise(value);
                if (!paise) {
                    return bad();
                }
                (flag == flag_stop_loss   ? o.stop_paise
                 : flag == flag_tick_size ? o.tick_paise
                                          : o.spot_paise) = *paise;
            }
        }

        const std::pair<bool, std::string_view> required[] = {
            {o.rest_base_uri.has_value(), flag_rest_base_uri},
            {o.session_path.has_value(), flag_session_path},
            {o.orders_path.has_value(), flag_orders_path},
            {o.place_path.has_value(), flag_place_path},
            {o.cancel_path.has_value(), flag_cancel_path},
            {o.feed_uri.has_value(), flag_feed_uri},
            {o.option_type.has_value(), flag_option_type},
            {o.stop_paise.has_value(), flag_stop_loss},
            {o.time_limit_s.has_value(), flag_time_limit_s},
            {o.slippage_ticks.has_value(), flag_slippage_ticks},
            {o.tick_paise.has_value(), flag_tick_size},
        };
        for (const auto& [given, flag] : required) {
            if (!given) {
                return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag};
            }
        }

        // Exactly one instrument source (ratified choice 3).
        const bool any_masters = o.dhan_master || o.xts_master || o.spot_paise || o.spot_file;
        const bool any_manual = o.xts_instrument_id || o.dhan_security_id;
        if (!any_masters && !any_manual) {
            return DrillArgFailure{DrillArgError::NOTHING_TO_DO, none, {}};
        }
        if (any_masters && any_manual) {
            return DrillArgFailure{DrillArgError::INVALID_VALUE, none,
                                   o.xts_instrument_id ? flag_xts_instrument_id
                                                       : flag_dhan_security_id};
        }
        if (o.spot_paise.has_value() && o.spot_file.has_value()) {
            return DrillArgFailure{DrillArgError::INVALID_VALUE, none, flag_spot_file};
        }
        const bool has_spot = o.spot_paise.has_value() || o.spot_file.has_value();
        const std::pair<bool, std::string_view> group_masters[] = {
            {o.dhan_master.has_value(), flag_dhan_master},
            {o.xts_master.has_value(), flag_xts_master},
            {has_spot, flag_spot_price},
        };
        const std::pair<bool, std::string_view> group_manual[] = {
            {o.xts_instrument_id.has_value(), flag_xts_instrument_id},
            {o.dhan_security_id.has_value(), flag_dhan_security_id},
        };
        const std::span<const std::pair<bool, std::string_view>> group =
            any_masters ? std::span<const std::pair<bool, std::string_view>>{group_masters}
                        : std::span<const std::pair<bool, std::string_view>>{group_manual};
        for (const auto& [given, flag] : group) {
            if (!given) {
                return DrillArgFailure{DrillArgError::INCOMPLETE, none, flag};
            }
        }
        return o;
    } catch (...) {
        return DrillArgFailure{DrillArgError::OUT_OF_MEMORY, args.size(), {}};
    }
}

std::optional<DrillGuardRefusal> check_strategy_guard(const StrategyOptions& options) noexcept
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
// Vocabulary, packets, latch
// ---------------------------------------------------------------------------

std::variant<StrategyVocabulary, ConfigError>
load_strategy_vocabulary(const ConfigSource& source) noexcept
{
    try {
        return load_vocabulary(source);
    } catch (...) {
        return ConfigError{ConfigErrorKind::OUT_OF_MEMORY, {}};
    }
}

StrategyPacket read_strategy_packet(std::span<const std::uint8_t> bytes,
                                    std::uint8_t exchange_segment, std::int32_t security_id,
                                    StrategyQuote& quote) noexcept
{
    if (bytes.size() < wire::header_size) {
        return StrategyPacket::OTHER;
    }
    const std::uint8_t code = bytes[wire::header_code_offset];
    if (code == wire::code_disconnect) {
        return StrategyPacket::DISCONNECT;
    }
    const std::uint8_t segment = bytes[wire::header_segment_offset];
    const auto security = static_cast<std::int32_t>(read_u32(bytes, wire::header_security_offset));
    if (code != wire::code_full || segment != exchange_segment || security != security_id) {
        return StrategyPacket::OTHER;
    }
    if (bytes.size() != wire::full_size ||
        read_u16(bytes, wire::header_length_offset) != wire::full_size) {
        return StrategyPacket::MALFORMED;
    }
    const std::optional<std::uint64_t> bid =
        price_paise(read_u32(bytes, wire::depth_offset + wire::depth_bid_price_offset));
    const std::optional<std::uint64_t> ask =
        price_paise(read_u32(bytes, wire::depth_offset + wire::depth_ask_price_offset));
    if (!bid || !ask || *bid > *ask) {
        return StrategyPacket::MALFORMED;
    }
    quote = StrategyQuote{*bid, *ask};
    return StrategyPacket::QUOTE;
}

bool StrategyLatch::claim_entry() noexcept
{
    if (entry_ || cause_) {
        return false;
    }
    entry_ = true;
    return true;
}

bool StrategyLatch::claim_exit() noexcept
{
    if (!entry_ || exit_) {
        return false;
    }
    exit_ = true;
    return true;
}

void StrategyLatch::trip(StrategyTripCause cause) noexcept
{
    if (!cause_) {
        cause_ = cause;
    }
}

// ---------------------------------------------------------------------------
// Report
// ---------------------------------------------------------------------------

std::string StrategyStepReport::render() const
{
    std::string line = "strategy";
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
        append_field(line, polls || exit_reason ? "window_ms" : "latency_ms",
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
    if (limit_paise) {
        append_field(line, "limit_paise", *limit_paise);
    }
    if (exit_reason) {
        append_field(line, "exit_reason", to_string(*exit_reason));
    }
    return line;
}

std::string StrategyReport::render_summary() const
{
    std::uint64_t failed = 0;
    std::uint64_t skipped = 0;
    for (const StrategyStepReport& s : steps) {
        failed += s.result == DrillStepResult::FAIL ? 1U : 0U;
        skipped += s.result == DrillStepResult::SKIPPED ? 1U : 0U;
    }
    std::string line = "strategy";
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
// Requests
// ---------------------------------------------------------------------------

std::optional<std::string> StrategyDrill::compose_place_body(const StrategyPlan& plan,
                                                             std::string_view side_value,
                                                             std::uint64_t quantity,
                                                             std::uint64_t limit_paise,
                                                             std::string_view tag) noexcept
{
    try {
        const CanaryVocabulary& v = plan.vocabulary.order;
        std::string b;
        b.push_back('{');
        append_member_name(b, v.instrument_field);
        b.append(std::to_string(plan.instrument.xts_instrument_id));
        b.push_back(',');
        append_member_name(b, v.side_field);
        append_quoted(b, side_value);
        b.push_back(',');
        append_member_name(b, v.quantity_field);
        b.append(std::to_string(quantity));
        b.push_back(',');
        append_member_name(b, v.limit_price_field);
        b.append(format_paise(limit_paise));
        b.push_back(',');
        append_member_name(b, v.tag_field);
        append_quoted(b, tag);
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
StrategyDrill::compose_cancel(const StrategyPlan& plan, const CanaryOrderId& order_id,
                              std::string_view tag) noexcept
{
    try {
        const CanaryVocabulary& v = plan.vocabulary.order;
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
                target.append(tag);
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
                append_quoted(body, tag);
            }
            body.push_back('}');
        }
        return std::pair<std::string, std::string>{std::move(target), std::move(body)};
    } catch (...) {
        return std::nullopt;
    }
}

void StrategyDrill::add_token_header(HttpRequest& request, const DrillRestVocabulary& vocabulary,
                                     const Credential& token)
{
    HttpHeader& header = request.headers.emplace_back();
    header.name = vocabulary.auth_header;
    const std::string_view value = CredentialAccess::view(token);
    header.value.reserve(value.size());
    header.value.append(value);
}

// ---------------------------------------------------------------------------
// Run
// ---------------------------------------------------------------------------

namespace {

struct BookPoll {
    std::optional<CanaryBookEntry> entry;  // The last entry read.
    std::optional<StrategyError> last_error;
    std::optional<std::uint16_t> last_status;
    std::uint32_t polls{0};
    milliseconds window{0};
    bool timed_out{false};
};

bool is_final(CanaryOrderState s) noexcept
{
    return s == CanaryOrderState::FILLED || s == CanaryOrderState::CANCELLED ||
           s == CanaryOrderState::REJECTED || s == CanaryOrderState::AMBIGUOUS;
}

StrategyStepReport step_report(StrategyStep step)
{
    return StrategyStepReport{step, DrillStepResult::FAIL, {}, {}, {}, {}, {}, {}, {}, {}};
}

}  // namespace

// The state of one run. Lives in namespace live_transport (not an anonymous
// one) because StrategyDrill names it as a friend.
class StrategyRun {
  public:
    StrategyRun(const StrategyPlan& plan, HttpTransportPort& rest,
                const DrillRestCredentials& credentials, DhanFeedTransportPort& feed,
                DrillClock& clock, StrategyLatch& latch) noexcept
        : plan_{plan}, rest_{rest}, credentials_{credentials}, feed_{feed}, clock_{clock},
          latch_{latch}
    {
    }

    StrategyReport run() noexcept;

  private:
    // Feed state, read by pump().
    void pump() noexcept;
    [[nodiscard]] bool fresh() const noexcept;
    // Sleeps `d` in feed ticks, reading the feed between them.
    void sleep_pumping(milliseconds d) noexcept;
    void close_feed() noexcept;

    HttpResult send(HttpRequest& request) noexcept;
    BookPoll poll_book(std::string_view tag, milliseconds window, std::uint64_t quantity,
                       bool until_final_or_filled, bool cancel_settled);

    // Steps. Each fills its report entry.
    bool run_feed();
    bool run_session();
    // The entry. Returns the filled quantity to manage, or nullopt when the
    // run is already decided (`outcome_` set).
    std::optional<std::uint64_t> run_entry();
    // Holds a full position; returns why the hold ended.
    StrategyExitReason run_hold();
    // Places and confirms the exit for `quantity`; sets `outcome_`.
    void run_exit(std::uint64_t quantity, bool manual_regardless);

    StrategyStepReport& at(StrategyStep step) noexcept
    {
        touched_[static_cast<std::size_t>(step)] = true;
        return report_.steps[static_cast<std::size_t>(step)];
    }
    void not_needed(StrategyStep step) noexcept
    {
        StrategyStepReport& s = at(step);
        s.result = DrillStepResult::SKIPPED;
    }
    StrategyReport finish(StrategyOutcome outcome) noexcept;

    const StrategyPlan& plan_;
    HttpTransportPort& rest_;
    const DrillRestCredentials& credentials_;
    DhanFeedTransportPort& feed_;
    DrillClock& clock_;
    StrategyLatch& latch_;

    StrategyReport report_;
    std::array<bool, strategy_step_count> touched_{};
    std::optional<Credential> token_;

    bool feed_open_{false};
    bool connected_{false};
    bool lost_{false};
    std::optional<StrategyQuote> quote_;
    std::chrono::steady_clock::time_point quote_time_{};

    std::chrono::steady_clock::time_point entry_submitted_{};
    std::uint64_t entry_limit_{0};
};

void StrategyRun::pump() noexcept
{
    if (!feed_open_) {
        return;
    }
    const auto now = clock_.now();
    for (std::size_t i = 0; i < max_frames_per_pump; ++i) {
        std::optional<DhanFeedFrame> frame = feed_.poll();
        if (!frame) {
            return;
        }
        switch (frame->kind) {
        case DhanFeedFrameKind::CONNECTED:
            if (!lost_) {
                connected_ = true;
            }
            break;
        case DhanFeedFrameKind::DISCONNECTED:
            lost_ = true;
            break;
        case DhanFeedFrameKind::HEARTBEAT:
            break;
        case DhanFeedFrameKind::PACKET: {
            if (!connected_ || lost_) {
                break;
            }
            StrategyQuote q;
            const StrategyPacket kind =
                read_strategy_packet(frame->payload, plan_.vocabulary.feed_segment,
                                     plan_.instrument.dhan_security_id, q);
            if (kind == StrategyPacket::QUOTE) {
                quote_ = q;
                quote_time_ = now;
            } else if (kind == StrategyPacket::DISCONNECT) {
                lost_ = true;
            }
            break;
        }
        }
    }
}

bool StrategyRun::fresh() const noexcept
{
    return connected_ && !lost_ && quote_.has_value() &&
           clock_.now() - quote_time_ <= plan_.vocabulary.feed_timeout;
}

void StrategyRun::sleep_pumping(milliseconds d) noexcept
{
    while (d > milliseconds{0}) {
        const milliseconds slice = std::min(d, feed_tick);
        clock_.sleep_for(slice);
        d -= slice;
        pump();
    }
}

void StrategyRun::close_feed() noexcept
{
    if (!feed_open_) {
        return;
    }
    feed_.close();
    for (std::size_t i = 0; i < max_drain_frames; ++i) {
        if (!feed_.poll()) {
            break;
        }
    }
    feed_open_ = false;
}

HttpResult StrategyRun::send(HttpRequest& request) noexcept
{
    try {
        StrategyDrill::add_token_header(request, plan_.session_vocabulary, *token_);
    } catch (...) {
        for (HttpHeader& header : request.headers) {
            secure_wipe(header.value);
        }
        return TransportFailure::NOT_SENT;
    }
    HttpResult result = rest_.send(request);
    for (HttpHeader& header : request.headers) {
        secure_wipe(header.value);
    }
    return result;
}

// Reads the book until the tagged entry is settled or `window` passes. With
// `cancel_settled`, an OPEN order is not settled. A failed query is counted
// and polling goes on.
BookPoll StrategyRun::poll_book(std::string_view tag, milliseconds window, std::uint64_t quantity,
                                bool until_final_or_filled, bool cancel_settled)
{
    BookPoll r;
    const auto start = clock_.now();
    const auto deadline = start + window;
    const auto settled = [&](const CanaryBookEntry& e) {
        if (e.filled >= quantity) {
            return true;
        }
        if (until_final_or_filled && is_final(e.state)) {
            return true;
        }
        return cancel_settled && e.state != CanaryOrderState::ABSENT &&
               e.state != CanaryOrderState::PENDING && e.state != CanaryOrderState::OPEN;
    };
    for (;;) {
        ++r.polls;
        HttpRequest request{
            std::string{strategy_operation_book}, HttpMethod::GET, plan_.orders_target, {}, {}};
        HttpResult result = send(request);
        if (!result.has_response()) {
            r.last_error = to_strategy_error(result.failure());
        } else {
            r.last_status = result.response().status;
            if (result.response().status != http_ok) {
                r.last_error = StrategyError::HTTP_STATUS_UNEXPECTED;
            } else {
                auto read = read_canary_book(result.response().body,
                                             plan_.session_vocabulary.orders_array_path,
                                             plan_.vocabulary.order, tag);
                if (const auto* e = std::get_if<JsonPathError>(&read)) {
                    r.last_error = to_strategy_error(*e);
                } else {
                    r.last_error.reset();
                    r.entry = std::get<CanaryBookEntry>(std::move(read));
                }
            }
        }
        wipe_response(result);
        pump();
        if (!r.last_error && r.entry && settled(*r.entry)) {
            break;
        }
        const auto now = clock_.now();
        if (now >= deadline) {
            r.timed_out = true;
            break;
        }
        const milliseconds remaining = std::chrono::duration_cast<milliseconds>(deadline - now);
        sleep_pumping(std::clamp(remaining, milliseconds{1}, plan_.vocabulary.order.poll_interval));
    }
    r.window = elapsed_ms(start, clock_.now());
    return r;
}

bool StrategyRun::run_feed()
{
    StrategyStepReport& step = at(StrategyStep::FEED);
    const DhanFeedSubscription subscription{
        DhanFeedMode::FULL,
        {DhanFeedInstrument{plan_.vocabulary.feed_segment, plan_.instrument.dhan_security_id}}};
    if (feed_.open(subscription) != DhanFeedOpenStatus::STARTED) {
        step.error = StrategyError::FEED_NOT_STARTED;
        return false;
    }
    feed_open_ = true;
    const auto start = clock_.now();
    const auto deadline = start + plan_.vocabulary.feed_timeout;
    pump();
    while (!fresh() && !lost_ && clock_.now() < deadline) {
        sleep_pumping(feed_tick);
    }
    step.latency = elapsed_ms(start, clock_.now());
    if (fresh()) {
        step.result = DrillStepResult::PASS;
        return true;
    }
    step.error = !connected_ ? StrategyError::FEED_NOT_CONNECTED
                 : lost_     ? StrategyError::FEED_LOST
                             : StrategyError::FEED_NO_QUOTE;
    return false;
}

bool StrategyRun::run_session()
{
    StrategyStepReport& step = at(StrategyStep::SESSION);
    HttpRequest request{
        std::string{strategy_operation_session}, HttpMethod::POST, plan_.session_target, {}, {}};
    std::optional<SecretString> body =
        HandshakeDrill::compose_session_body(plan_.session_vocabulary, credentials_);
    if (!body) {
        step.error = StrategyError::REQUEST_COMPOSITION_FAILED;
        return false;
    }
    request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
    request.body.reserve(body->view().size());
    request.body.append(body->view());
    const auto start = clock_.now();
    HttpResult result = rest_.send(request);
    step.latency = elapsed_ms(start, clock_.now());
    secure_wipe(request.body);
    if (!result.has_response()) {
        step.error = to_strategy_error(result.failure());
    } else {
        step.http_status = result.response().status;
        if (result.response().status != http_ok) {
            step.error = StrategyError::HTTP_STATUS_UNEXPECTED;
        } else {
            auto taken =
                json_take_credential(result.response().body, plan_.session_vocabulary.token_path);
            if (const auto* e = std::get_if<JsonPathError>(&taken)) {
                step.error = to_strategy_error(*e);
            } else {
                token_.emplace(std::get<Credential>(std::move(taken)));
                step.result = DrillStepResult::PASS;
            }
        }
    }
    wipe_response(result);
    pump();
    return token_.has_value();
}

std::optional<std::uint64_t> StrategyRun::run_entry()
{
    const std::uint64_t lot = plan_.instrument.lot_size;

    // ENTRY_PLACE: a SELL of one lot at the current best bid.
    std::optional<CanaryOrderId> order_id;
    bool place_refused = false;  // A 4xx answer: the venue refused the request.
    {
        StrategyStepReport& step = at(StrategyStep::ENTRY_PLACE);
        pump();
        if (!fresh()) {
            step.error = lost_ ? StrategyError::FEED_LOST : StrategyError::FEED_STALE;
            report_.outcome = StrategyOutcome::FAIL;
            return std::nullopt;
        }
        entry_limit_ = quote_->bid_paise;
        step.limit_paise = entry_limit_;
        if (entry_limit_ % plan_.instrument.tick_paise != 0) {
            step.error = StrategyError::PRICE_INVALID;
            report_.outcome = StrategyOutcome::FAIL;
            return std::nullopt;
        }
        std::optional<std::string> body = StrategyDrill::compose_place_body(
            plan_, plan_.vocabulary.side_sell_value, lot, entry_limit_, plan_.entry_tag);
        if (!body) {
            step.error = StrategyError::REQUEST_COMPOSITION_FAILED;
            report_.outcome = StrategyOutcome::FAIL;
            return std::nullopt;
        }
        if (!latch_.claim_entry()) {
            step.error = StrategyError::LATCH_TRIPPED;
            report_.outcome = StrategyOutcome::FAIL;
            return std::nullopt;
        }
        HttpRequest request{std::string{strategy_operation_place},
                            HttpMethod::POST,
                            plan_.place_target,
                            {HttpHeader{"Content-Type", "application/json"}},
                            std::move(*body)};
        // Ratified choice 4: the time limit runs from the submission.
        entry_submitted_ = clock_.now();
        HttpResult result = send(request);
        step.latency = elapsed_ms(entry_submitted_, clock_.now());
        if (!result.has_response()) {
            step.error = to_strategy_error(result.failure());
            if (result.failure() == TransportFailure::NOT_SENT) {
                // Certainly never left the process: nothing was placed.
                report_.outcome = StrategyOutcome::FAIL;
                return std::nullopt;
            }
            latch_.trip(StrategyTripCause::PLACEMENT_UNCERTAIN);
        } else {
            const std::uint16_t status = result.response().status;
            step.http_status = status;
            if (status == http_ok) {
                auto id = read_canary_order_id(result.response().body, plan_.vocabulary.order);
                if (const auto* e = std::get_if<JsonPathError>(&id)) {
                    step.error = to_strategy_error(*e);
                    latch_.trip(StrategyTripCause::PLACEMENT_UNCERTAIN);
                } else {
                    order_id = std::get<CanaryOrderId>(std::move(id));
                    step.result = DrillStepResult::PASS;
                }
            } else {
                step.error = StrategyError::HTTP_STATUS_UNEXPECTED;
                if (status >= 400 && status < 500) {
                    place_refused = true;
                } else {
                    latch_.trip(StrategyTripCause::PLACEMENT_UNCERTAIN);
                }
            }
        }
        wipe_response(result);
    }

    // ENTRY_CONFIRM: from here on an order may exist, so the book is read
    // even when the placement failed.
    std::uint64_t filled = 0;
    {
        const BookPoll polled = poll_book(plan_.entry_tag, strategy_fill_window, lot, true, false);
        StrategyStepReport& step = at(StrategyStep::ENTRY_CONFIRM);
        step.http_status = polled.last_status;
        step.latency = polled.window;
        step.polls = polled.polls;
        const std::optional<CanaryBookEntry>& entry = polled.entry;
        if (entry) {
            step.observed = entry->state;
            step.filled = entry->filled;
        }
        if (entry && entry->order_id) {
            if (!order_id) {
                order_id = entry->order_id;
            } else if (order_id->text != entry->order_id->text) {
                step.error = StrategyError::ORDER_AMBIGUOUS;
                latch_.trip(StrategyTripCause::ORDER_AMBIGUOUS);
                report_.outcome = StrategyOutcome::MANUAL_ACTION_REQUIRED;
                return std::nullopt;
            }
        }
        const CanaryOrderState state = entry ? entry->state : CanaryOrderState::ABSENT;
        filled = entry ? entry->filled : 0;

        if (state == CanaryOrderState::AMBIGUOUS) {
            step.error = StrategyError::ORDER_AMBIGUOUS;
            latch_.trip(StrategyTripCause::ORDER_AMBIGUOUS);
            report_.outcome = StrategyOutcome::MANUAL_ACTION_REQUIRED;
            return std::nullopt;
        }
        if (filled > lot) {
            step.error = StrategyError::UNEXPECTED_STATE;
            latch_.trip(StrategyTripCause::UNEXPECTED_STATE);
            report_.outcome = StrategyOutcome::MANUAL_ACTION_REQUIRED;
            return std::nullopt;
        }
        if (filled == lot) {
            if (place_refused) {
                step.error = StrategyError::UNEXPECTED_STATE;
                latch_.trip(StrategyTripCause::UNEXPECTED_STATE);
            } else {
                step.result = DrillStepResult::PASS;
            }
            not_needed(StrategyStep::ENTRY_CANCEL);
            not_needed(StrategyStep::ENTRY_CANCEL_CONFIRM);
            return lot;
        }
        if (filled == 0 && state == CanaryOrderState::REJECTED) {
            step.error = StrategyError::ORDER_REJECTED;
            report_.outcome = StrategyOutcome::FAIL;
            return std::nullopt;
        }
        if (filled == 0 && state == CanaryOrderState::CANCELLED) {
            step.error = StrategyError::UNEXPECTED_STATE;
            latch_.trip(StrategyTripCause::UNEXPECTED_STATE);
            report_.outcome = StrategyOutcome::FAIL;
            return std::nullopt;
        }
        if (filled == 0 && state == CanaryOrderState::ABSENT && place_refused) {
            // The venue refused the request and the book never showed the
            // order: nothing is working.
            step.error = StrategyError::STATE_TIMEOUT;
            report_.outcome = StrategyOutcome::FAIL;
            return std::nullopt;
        }
        // Not fully filled in the window: cancel the rest.
        if (filled > 0) {
            step.error = StrategyError::PARTIAL_FILL;
            latch_.trip(StrategyTripCause::PARTIAL_FILL);
        } else {
            step.error = StrategyError::STATE_TIMEOUT;
            if (state != CanaryOrderState::OPEN || place_refused) {
                latch_.trip(StrategyTripCause::ENTRY_NOT_CONFIRMED);
            }
        }
    }

    // ENTRY_CANCEL
    {
        StrategyStepReport& step = at(StrategyStep::ENTRY_CANCEL);
        if (!order_id) {
            step.error = StrategyError::ORDER_ID_UNKNOWN;
            latch_.trip(StrategyTripCause::CANCEL_FAILED);
        } else {
            std::optional<std::pair<std::string, std::string>> cancel =
                StrategyDrill::compose_cancel(plan_, *order_id, plan_.entry_tag);
            if (!cancel) {
                step.error = StrategyError::REQUEST_COMPOSITION_FAILED;
                latch_.trip(StrategyTripCause::CANCEL_FAILED);
            } else {
                HttpRequest request{std::string{strategy_operation_cancel},
                                    plan_.vocabulary.order.cancel_method,
                                    std::move(cancel->first),
                                    {},
                                    std::move(cancel->second)};
                if (!request.body.empty()) {
                    request.headers.push_back(HttpHeader{"Content-Type", "application/json"});
                }
                const auto start = clock_.now();
                HttpResult result = send(request);
                step.latency = elapsed_ms(start, clock_.now());
                if (!result.has_response()) {
                    step.error = to_strategy_error(result.failure());
                    latch_.trip(StrategyTripCause::CANCEL_FAILED);
                } else {
                    step.http_status = result.response().status;
                    if (result.response().status == http_ok) {
                        step.result = DrillStepResult::PASS;
                    } else {
                        step.error = StrategyError::HTTP_STATUS_UNEXPECTED;
                        latch_.trip(StrategyTripCause::CANCEL_FAILED);
                    }
                }
                wipe_response(result);
            }
        }
    }

    // ENTRY_CANCEL_CONFIRM: read the book whatever the cancel's answer was.
    {
        const BookPoll polled =
            poll_book(plan_.entry_tag, plan_.vocabulary.order.state_timeout, lot, false, true);
        StrategyStepReport& step = at(StrategyStep::ENTRY_CANCEL_CONFIRM);
        step.http_status = polled.last_status;
        step.latency = polled.window;
        step.polls = polled.polls;
        const CanaryOrderState state =
            polled.entry ? polled.entry->state : CanaryOrderState::ABSENT;
        if (polled.entry) {
            step.observed = state;
            step.filled = polled.entry->filled;
            filled = std::max(filled, polled.entry->filled);
        }
        if (state == CanaryOrderState::AMBIGUOUS) {
            step.error = StrategyError::ORDER_AMBIGUOUS;
            latch_.trip(StrategyTripCause::ORDER_AMBIGUOUS);
            report_.outcome = StrategyOutcome::MANUAL_ACTION_REQUIRED;
            return std::nullopt;
        }
        if (filled > lot) {
            step.error = StrategyError::UNEXPECTED_STATE;
            latch_.trip(StrategyTripCause::UNEXPECTED_STATE);
            report_.outcome = StrategyOutcome::MANUAL_ACTION_REQUIRED;
            return std::nullopt;
        }
        if (polled.timed_out) {
            step.error = StrategyError::STATE_TIMEOUT;
            latch_.trip(StrategyTripCause::CANCEL_NOT_CONFIRMED);
        } else if (state == CanaryOrderState::CANCELLED || state == CanaryOrderState::REJECTED) {
            if (state == CanaryOrderState::REJECTED) {
                step.error = StrategyError::UNEXPECTED_STATE;
                latch_.trip(StrategyTripCause::UNEXPECTED_STATE);
            } else {
                step.result = DrillStepResult::PASS;
            }
        } else if (filled == 0) {  // FILLED with nothing filled.
            step.error = StrategyError::UNEXPECTED_STATE;
            latch_.trip(StrategyTripCause::UNEXPECTED_STATE);
            report_.outcome = StrategyOutcome::MANUAL_ACTION_REQUIRED;
            return std::nullopt;
        }

        if (filled == 0) {
            // Nothing filled. A confirmed cancel (or a rejection) leaves
            // nothing working; anything else may still be working.
            report_.outcome =
                polled.timed_out ? StrategyOutcome::MANUAL_ACTION_REQUIRED : StrategyOutcome::FAIL;
            return std::nullopt;
        }
        // A fill of any size that was not confirmed in the window is squared
        // off at once (ratified choice 5).
        if (filled < lot) {
            if (!step.error) {
                step.error = StrategyError::PARTIAL_FILL;
            }
            latch_.trip(StrategyTripCause::PARTIAL_FILL);
        } else {
            if (!step.error) {
                step.error = StrategyError::UNEXPECTED_STATE;
            }
            latch_.trip(StrategyTripCause::UNEXPECTED_STATE);
        }
        step.result = DrillStepResult::FAIL;
    }
    StrategyStepReport& hold = at(StrategyStep::HOLD);
    hold.result = DrillStepResult::SKIPPED;
    hold.exit_reason = StrategyExitReason::ENTRY_INCOMPLETE;
    run_exit(filled, true);
    return std::nullopt;
}

StrategyExitReason StrategyRun::run_hold()
{
    StrategyStepReport& step = at(StrategyStep::HOLD);
    const auto start = clock_.now();
    const auto deadline = entry_submitted_ + plan_.envelope.time_limit;
    // At most strategy_max_price_paise + strategy_max_stop_paise: no overflow.
    const std::uint64_t stop_price = entry_limit_ + plan_.envelope.stop_paise;
    StrategyExitReason reason = StrategyExitReason::TIME_LIMIT;
    for (;;) {
        pump();
        if (lost_) {
            reason = StrategyExitReason::FEED_LOST;
            break;
        }
        if (!fresh()) {
            reason = StrategyExitReason::FEED_STALE;
            break;
        }
        if (quote_->ask_paise >= stop_price) {
            reason = StrategyExitReason::STOP_LOSS;
            break;
        }
        const auto now = clock_.now();
        if (now >= deadline) {
            reason = StrategyExitReason::TIME_LIMIT;
            break;
        }
        const milliseconds remaining = std::chrono::duration_cast<milliseconds>(deadline - now);
        clock_.sleep_for(std::clamp(remaining, milliseconds{1}, feed_tick));
    }
    step.latency = elapsed_ms(start, clock_.now());
    step.exit_reason = reason;
    if (reason == StrategyExitReason::FEED_LOST) {
        step.error = StrategyError::FEED_LOST;
        latch_.trip(StrategyTripCause::FEED_LOST);
    } else if (reason == StrategyExitReason::FEED_STALE) {
        step.error = StrategyError::FEED_STALE;
        latch_.trip(StrategyTripCause::FEED_STALE);
    } else {
        step.result = DrillStepResult::PASS;
    }
    return reason;
}

void StrategyRun::run_exit(std::uint64_t quantity, bool manual_regardless)
{
    const auto manual = [this](StrategyTripCause cause) {
        latch_.trip(cause);
        report_.outcome = StrategyOutcome::MANUAL_ACTION_REQUIRED;
    };

    // EXIT_PLACE: a BUY of the position at the best ask plus the buffer. A
    // stale quote is still the best price known; the exit goes out anyway,
    // since holding the position unwatched is worse.
    std::optional<CanaryOrderId> order_id;
    {
        StrategyStepReport& step = at(StrategyStep::EXIT_PLACE);
        pump();
        if (!quote_) {
            step.error = StrategyError::FEED_NO_QUOTE;
            manual(StrategyTripCause::EXIT_NOT_FILLED);
            return;
        }
        const std::uint64_t tick = plan_.instrument.tick_paise;
        // Up to the tick, then the buffer: at most a few times the price
        // ceiling, far below overflow.
        const std::uint64_t ask = (quote_->ask_paise + tick - 1) / tick * tick;
        const std::uint64_t limit = ask + tick * plan_.envelope.slippage_ticks;
        step.limit_paise = limit;
        if (limit > strategy_max_price_paise) {
            step.error = StrategyError::PRICE_INVALID;
            manual(StrategyTripCause::EXIT_NOT_FILLED);
            return;
        }
        std::optional<std::string> body = StrategyDrill::compose_place_body(
            plan_, plan_.vocabulary.order.side_buy_value, quantity, limit, plan_.exit_tag);
        if (!body) {
            step.error = StrategyError::REQUEST_COMPOSITION_FAILED;
            manual(StrategyTripCause::EXIT_NOT_FILLED);
            return;
        }
        if (!latch_.claim_exit()) {
            step.error = StrategyError::LATCH_TRIPPED;
            manual(StrategyTripCause::EXIT_NOT_FILLED);
            return;
        }
        HttpRequest request{std::string{strategy_operation_place},
                            HttpMethod::POST,
                            plan_.place_target,
                            {HttpHeader{"Content-Type", "application/json"}},
                            std::move(*body)};
        const auto start = clock_.now();
        HttpResult result = send(request);
        step.latency = elapsed_ms(start, clock_.now());
        if (!result.has_response()) {
            step.error = to_strategy_error(result.failure());
            if (result.failure() == TransportFailure::NOT_SENT) {
                // Nothing was placed: the position is still open.
                wipe_response(result);
                manual(StrategyTripCause::EXIT_NOT_FILLED);
                return;
            }
            latch_.trip(StrategyTripCause::EXIT_UNCERTAIN);
        } else {
            const std::uint16_t status = result.response().status;
            step.http_status = status;
            if (status == http_ok) {
                auto id = read_canary_order_id(result.response().body, plan_.vocabulary.order);
                if (const auto* e = std::get_if<JsonPathError>(&id)) {
                    step.error = to_strategy_error(*e);
                    latch_.trip(StrategyTripCause::EXIT_UNCERTAIN);
                } else {
                    order_id = std::get<CanaryOrderId>(std::move(id));
                    step.result = DrillStepResult::PASS;
                }
            } else {
                step.error = StrategyError::HTTP_STATUS_UNEXPECTED;
                latch_.trip(status >= 400 && status < 500 ? StrategyTripCause::EXIT_REJECTED
                                                          : StrategyTripCause::EXIT_UNCERTAIN);
            }
        }
        wipe_response(result);
    }

    // EXIT_CONFIRM: the book is read whatever the placement's answer was, so
    // that a placed exit is found. An exit not filled in the window is left
    // working (ratified choice 6).
    StrategyStepReport& step = at(StrategyStep::EXIT_CONFIRM);
    const BookPoll polled = poll_book(plan_.exit_tag, strategy_fill_window, quantity, true, false);
    step.http_status = polled.last_status;
    step.latency = polled.window;
    step.polls = polled.polls;
    const CanaryOrderState state = polled.entry ? polled.entry->state : CanaryOrderState::ABSENT;
    const std::uint64_t filled = polled.entry ? polled.entry->filled : 0;
    if (polled.entry) {
        step.observed = state;
        step.filled = filled;
        if (order_id && polled.entry->order_id && order_id->text != polled.entry->order_id->text) {
            step.error = StrategyError::ORDER_AMBIGUOUS;
            manual(StrategyTripCause::ORDER_AMBIGUOUS);
            return;
        }
    }
    if (state == CanaryOrderState::AMBIGUOUS) {
        step.error = StrategyError::ORDER_AMBIGUOUS;
        manual(StrategyTripCause::ORDER_AMBIGUOUS);
    } else if (filled > quantity) {
        step.error = StrategyError::UNEXPECTED_STATE;
        manual(StrategyTripCause::UNEXPECTED_STATE);
    } else if (filled == quantity) {
        step.result = DrillStepResult::PASS;
        report_.outcome = manual_regardless || latch_.tripped()
                              ? StrategyOutcome::MANUAL_ACTION_REQUIRED
                              : StrategyOutcome::PASS;
    } else if (state == CanaryOrderState::REJECTED || state == CanaryOrderState::CANCELLED) {
        step.error = StrategyError::ORDER_REJECTED;
        manual(StrategyTripCause::EXIT_REJECTED);
    } else {
        step.error = filled > 0 ? StrategyError::PARTIAL_FILL : StrategyError::STATE_TIMEOUT;
        manual(StrategyTripCause::EXIT_NOT_FILLED);
    }
}

StrategyReport StrategyRun::finish(StrategyOutcome outcome) noexcept
{
    close_feed();
    for (std::size_t i = 0; i < report_.steps.size(); ++i) {
        if (!touched_[i]) {
            report_.steps[i].result = DrillStepResult::SKIPPED;
            report_.steps[i].error = StrategyError::PREREQUISITE_FAILED;
        }
    }
    report_.outcome = outcome;
    report_.trip = latch_.cause();
    return std::move(report_);
}

StrategyReport StrategyRun::run() noexcept
{
    try {
        report_.steps.reserve(strategy_step_count);
        for (std::size_t i = 0; i < strategy_step_count; ++i) {
            report_.steps.push_back(step_report(static_cast<StrategyStep>(i)));
        }
    } catch (...) {
        StrategyReport empty;
        empty.outcome = StrategyOutcome::FAIL;
        return empty;  // Nothing ran.
    }

    try {
        // The envelope again, so that no caller can place outside it.
        const StrategyInstrument& in = plan_.instrument;
        if (check_strategy_envelope(plan_.envelope) || in.lot_size != strategy_lot_size ||
            in.tick_paise == 0 || in.tick_paise > strategy_max_price_paise ||
            in.xts_instrument_id == 0 || in.xts_instrument_id > canary_max_instrument_id ||
            in.dhan_security_id <= 0 || plan_.entry_tag.empty() ||
            plan_.entry_tag.size() > max_canary_tag_size || plan_.exit_tag.empty() ||
            plan_.exit_tag.size() > max_canary_tag_size || plan_.entry_tag == plan_.exit_tag ||
            plan_.vocabulary.feed_timeout <= milliseconds{0}) {
            return finish(StrategyOutcome::FAIL);
        }

        if (!run_feed() || !run_session()) {
            return finish(StrategyOutcome::FAIL);
        }
        const std::optional<std::uint64_t> position = run_entry();
        if (!position) {
            return finish(report_.outcome);
        }
        run_hold();
        run_exit(*position, false);
        return finish(report_.outcome);
    } catch (...) {
        // An allocation failure part way: an order may exist.
        return finish(latch_.entry_claimed() ? StrategyOutcome::MANUAL_ACTION_REQUIRED
                                             : StrategyOutcome::FAIL);
    }
}

StrategyReport StrategyDrill::run(const StrategyPlan& plan, HttpTransportPort& rest,
                                  const DrillRestCredentials& credentials,
                                  DhanFeedTransportPort& feed, DrillClock& clock,
                                  StrategyLatch& latch) noexcept
{
    StrategyRun run{plan, rest, credentials, feed, clock, latch};
    return run.run();
}

// ---------------------------------------------------------------------------
// Command-line driver
// ---------------------------------------------------------------------------

std::string_view strategy_usage() noexcept
{
    return "usage: live_strategy_drill --execute-strategy --auth-id=<gate id>\n"
           "  --rest-base-uri=<https base URI> --session-path=</path> --orders-path=</path>\n"
           "  --place-path=</path> --cancel-path=</path> --feed-uri=<wss URI>\n"
           "  --option-type=<CALL|PUT> --stop-loss=<points> --time-limit-s=<seconds>\n"
           "  --slippage-ticks=<n> --tick-size=<rupees>\n"
           "  and exactly one instrument source:\n"
           "    --dhan-master=<file> --xts-master=<file> (--spot-price=<rupees> | --spot-file=<file>)\n"
           "    --xts-instrument-id=<n> --dhan-security-id=<n>\n"
           "  [--LT_KEY=value ...]\n"
           "One SELL of exactly 65 (one lot) at the best bid, then one BUY of the filled\n"
           "quantity at the best ask plus the slippage buffer. Envelope: stop loss 0.01 to 10.00\n"
           "points, time limit 1 to 300 s from the entry submission, slippage 1 to 20 ticks.\n"
           "Credentials come only from the environment variables STRATEGY_REST_APP_KEY,\n"
           "STRATEGY_REST_SECRET_KEY, STRATEGY_FEED_TOKEN, and STRATEGY_FEED_CLIENT_ID; each is\n"
           "removed once read. Limits (LT_*), the session vocabulary (LT_DRILL_*), the feed\n"
           "vocabulary (LT_DHAN_*), the master formats (LT_MAP_*), and the order vocabulary\n"
           "(LT_STRATEGY_*) come from --LT_KEY=value or the environment, with no defaults.\n"
           "Running against a real endpoint needs every TPLAT-044 section 9.4 precondition and\n"
           "the TPLAT-065 run gate (TPLAT-082).\n"
           "Exit codes: 0 PASS (flat), 1 FAIL (nothing filled, nothing working), 2 refused,\n"
           "3 setup failed, 4 MANUAL_ACTION_REQUIRED (square off or check from the dealer\n"
           "terminal now).";
}

namespace {

std::string refusal(std::string_view what, std::string_view kind)
{
    std::string line = "strategy refused:";
    append_field(line, what, kind);
    return line;
}

int config_failure(StrategyEnvironment& environment, const ConfigError& error)
{
    std::string line = refusal("config_error", to_string(error.kind));
    if (!error.key.empty()) {
        append_field(line, "key", error.key);
    }
    environment.err(line);
    return strategy_exit_setup_failed;
}

int envelope_failure(StrategyEnvironment& environment, StrategyEnvelopeRefusal why)
{
    environment.err(refusal("envelope", to_string(why)));
    return strategy_exit_refused;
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

struct ResolvedInstrument {
    StrategyInstrument instrument;
    std::optional<MappedInstrument> mapped;  // Masters mode only.
};

// The instrument from the masters or the manual ids, checked against the
// envelope. Returns an exit code on refusal.
std::variant<ResolvedInstrument, int> resolve_instrument(const StrategyOptions& options,
                                                         const ConfigSource& source,
                                                         StrategyEnvironment& environment)
{
    ResolvedInstrument r;
    r.instrument.lot_size = strategy_lot_size;
    r.instrument.tick_paise = *options.tick_paise;
    if (r.instrument.tick_paise > strategy_max_price_paise) {
        return envelope_failure(environment, StrategyEnvelopeRefusal::TICK_INVALID);
    }
    if (!options.masters_mode()) {
        // Manual ids: the operator vouches for the contract (lot and tick).
        if (*options.xts_instrument_id > canary_max_instrument_id ||
            *options.dhan_security_id >
                static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
            return envelope_failure(environment, StrategyEnvelopeRefusal::INSTRUMENT_INVALID);
        }
        r.instrument.xts_instrument_id = *options.xts_instrument_id;
        r.instrument.dhan_security_id = static_cast<std::int32_t>(*options.dhan_security_id);
        return r;
    }

    auto dhan_format = load_master_format(source, master_prefix_dhan);
    if (const auto* e = std::get_if<ConfigError>(&dhan_format)) {
        return config_failure(environment, *e);
    }
    auto xts_format = load_master_format(source, master_prefix_xts);
    if (const auto* e = std::get_if<ConfigError>(&xts_format)) {
        return config_failure(environment, *e);
    }
    const std::string underlying = std::get<MasterFormat>(dhan_format).underlying_value;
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
            return strategy_exit_setup_failed;
        }
        std::string& text = std::get<std::string>(content);
        auto loaded = name == "DHAN" ? mapper.load_dhan_master(text) : mapper.load_xts_master(text);
        if (const auto* e = std::get_if<MasterLoadError>(&loaded)) {
            std::string line = refusal("master_error", to_string(e->kind));
            append_field(line, "master", name);
            append_field(line, "line", static_cast<std::uint64_t>(e->line));
            environment.err(line);
            return strategy_exit_setup_failed;
        }
    }

    std::uint64_t spot_paise = 0;
    if (options.spot_paise) {
        spot_paise = *options.spot_paise;
    } else if (options.spot_file) {
        auto content = environment.read_master(*options.spot_file);
        if (const auto* e = std::get_if<MasterFileError>(&content)) {
            std::string line = refusal("file_error", to_string(*e));
            append_field(line, "file", "SPOT");
            environment.err(line);
            return strategy_exit_setup_failed;
        }
        const std::string& text = std::get<std::string>(content);
        const auto parsed_spot = parse_spot_from_health_json(text);
        if (!parsed_spot) {
            std::string line = refusal("spot_error", "SPOT_UNAVAILABLE");
            environment.err(line);
            return strategy_exit_setup_failed;
        }
        spot_paise = *parsed_spot;
    } else {
        return strategy_exit_setup_failed;
    }

    const std::optional<std::string> date = environment.run_date();
    if (!date || !parse_master_date(*date) || date->size() != 10) {
        environment.err(refusal("setup_error", "RUN_DATE_UNAVAILABLE"));
        return strategy_exit_setup_failed;
    }
    r.mapped = mapper.resolve_otm_strike(underlying, spot_paise, strategy_otm_basis_points,
                                         strategy_strike_step_paise, *options.option_type, *date);
    if (!r.mapped) {
        return envelope_failure(environment, StrategyEnvelopeRefusal::INSTRUMENT_NOT_FOUND);
    }
    if (r.mapped->lot_size != strategy_lot_size) {
        return envelope_failure(environment, StrategyEnvelopeRefusal::LOT_SIZE_MISMATCH);
    }
    if (r.mapped->tick_size_paise != 0 && r.mapped->tick_size_paise != r.instrument.tick_paise) {
        return envelope_failure(environment, StrategyEnvelopeRefusal::TICK_MISMATCH);
    }
    if (r.mapped->xts_instrument_id > canary_max_instrument_id ||
        r.mapped->dhan_security_id >
            static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) {
        return envelope_failure(environment, StrategyEnvelopeRefusal::INSTRUMENT_INVALID);
    }
    r.instrument.xts_instrument_id = r.mapped->xts_instrument_id;
    r.instrument.dhan_security_id = static_cast<std::int32_t>(r.mapped->dhan_security_id);
    return r;
}

int run_cli(std::span<const std::string_view> args, StrategyEnvironment& environment)
{
    auto parsed = parse_strategy_arguments(args);
    if (const auto* failure = std::get_if<DrillArgFailure>(&parsed)) {
        std::string line = refusal("argument_error", to_string(failure->kind));
        if (failure->argument < args.size()) {
            append_field(line, "argument", static_cast<std::uint64_t>(failure->argument + 1));
        }
        if (!failure->flag.empty()) {
            append_field(line, "flag", failure->flag);
        }
        environment.err(line);
        environment.err(strategy_usage());
        return strategy_exit_refused;
    }
    const StrategyOptions& options = std::get<StrategyOptions>(parsed);
    if (const std::optional<DrillGuardRefusal> refused = check_strategy_guard(options)) {
        environment.err(refusal("guard", to_string(*refused)));
        environment.err(strategy_usage());
        return strategy_exit_refused;
    }
    const StrategyEnvelope envelope = options.envelope();
    if (const std::optional<StrategyEnvelopeRefusal> r = check_strategy_envelope(envelope)) {
        return envelope_failure(environment, *r);
    }

    // Configuration first: no file is read, no credential is taken, and no
    // transport is created while any value is wrong.
    const LayeredConfigSource source{options.config, environment.configuration()};
    auto loaded = load_rest_config(source);
    if (const auto* e = std::get_if<ConfigError>(&loaded)) {
        return config_failure(environment, *e);
    }
    const RestConfig rest_config = std::get<RestConfig>(std::move(loaded));
    auto stream = load_stream_config(source, key_dhan_feed_uri);
    if (const auto* e = std::get_if<ConfigError>(&stream)) {
        return config_failure(environment, *e);
    }
    const StreamConfig stream_config = std::get<StreamConfig>(std::move(stream));
    auto dhan_vocabulary = load_dhan_vocabulary(source);
    if (const auto* e = std::get_if<ConfigError>(&dhan_vocabulary)) {
        return config_failure(environment, *e);
    }
    auto session_vocabulary = load_drill_rest_vocabulary(source);
    if (const auto* e = std::get_if<ConfigError>(&session_vocabulary)) {
        return config_failure(environment, *e);
    }
    auto vocabulary = load_strategy_vocabulary(source);
    if (const auto* e = std::get_if<ConfigError>(&vocabulary)) {
        return config_failure(environment, *e);
    }

    StrategyPlan plan;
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
    plan.vocabulary = std::get<StrategyVocabulary>(std::move(vocabulary));
    plan.envelope = envelope;

    auto resolved = resolve_instrument(options, source, environment);
    if (const int* code = std::get_if<int>(&resolved)) {
        return *code;
    }
    const ResolvedInstrument& instrument = std::get<ResolvedInstrument>(resolved);
    plan.instrument = instrument.instrument;

    // The subscription must be encodable with the injected feed vocabulary.
    const DhanFeedSubscription subscription{
        DhanFeedMode::FULL,
        {DhanFeedInstrument{plan.vocabulary.feed_segment, plan.instrument.dhan_security_id}}};
    if (!DhanFeedProtocol{std::get<DhanVocabulary>(dhan_vocabulary)}.encode(subscription)) {
        return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                       std::string{key_strategy_feed_segment}});
    }

    const std::uint64_t seed = environment.order_tag_seed();
    std::optional<std::string> entry_tag = make_canary_tag(plan.vocabulary.order.tag_prefix, seed);
    std::optional<std::string> exit_tag =
        make_canary_tag(plan.vocabulary.order.tag_prefix, seed + 1);
    if (!entry_tag || !exit_tag || *entry_tag == *exit_tag) {
        return config_failure(environment, ConfigError{ConfigErrorKind::INVALID_VALUE,
                                                       std::string{"LT_STRATEGY_TAG_PREFIX"}});
    }
    plan.entry_tag = std::move(*entry_tag);
    plan.exit_tag = std::move(*exit_tag);

    auto rest_taken = environment.take_rest_credentials();
    if (const auto* f = std::get_if<DrillCredentialFailure>(&rest_taken)) {
        std::string line = refusal("credential_error", to_string(f->kind));
        append_field(line, "variable", f->variable);
        environment.err(line);
        return strategy_exit_setup_failed;
    }
    const DrillRestCredentials credentials = std::get<DrillRestCredentials>(std::move(rest_taken));
    auto feed_taken = environment.take_feed_credentials();
    if (const auto* f = std::get_if<DrillCredentialFailure>(&feed_taken)) {
        std::string line = refusal("credential_error", to_string(f->kind));
        append_field(line, "variable", f->variable);
        environment.err(line);
        return strategy_exit_setup_failed;
    }

    auto made_rest = environment.make_rest_transport(rest_config);
    if (const auto* e = std::get_if<StartupError>(&made_rest)) {
        std::string line = refusal("startup_error", to_string(e->kind));
        append_field(line, "transport", "REST");
        append_field(line, "os_error", static_cast<std::uint64_t>(e->os_error));
        environment.err(line);
        return strategy_exit_setup_failed;
    }
    const std::unique_ptr<HttpTransportPort> rest =
        std::get<std::unique_ptr<HttpTransportPort>>(std::move(made_rest));
    auto made_feed = environment.make_feed_transport(
        stream_config, std::get<DhanVocabulary>(std::move(dhan_vocabulary)),
        std::get<WinDhanFeedTransport::Credentials>(std::move(feed_taken)));
    if (const auto* e = std::get_if<StartupError>(&made_feed)) {
        std::string line = refusal("startup_error", to_string(e->kind));
        append_field(line, "transport", "FEED");
        append_field(line, "os_error", static_cast<std::uint64_t>(e->os_error));
        environment.err(line);
        return strategy_exit_setup_failed;
    }
    const std::unique_ptr<DhanFeedTransportPort> feed =
        std::get<std::unique_ptr<DhanFeedTransportPort>>(std::move(made_feed));

    std::string line = "strategy";
    append_field(line, "envelope", "PASS");
    append_field(line, "lot", plan.instrument.lot_size);
    append_field(line, "stop_paise", envelope.stop_paise);
    append_field(line, "time_limit_s", static_cast<std::uint64_t>(envelope.time_limit.count()));
    append_field(line, "slippage_ticks", static_cast<std::uint64_t>(envelope.slippage_ticks));
    append_field(line, "tick_paise", plan.instrument.tick_paise);
    append_field(line, "option_type", to_string(*options.option_type));
    append_field(line, "source", instrument.mapped ? "MASTERS" : "MANUAL");
    if (instrument.mapped) {
        append_field(line, "expiry", instrument.mapped->key.expiry_date);
        append_field(line, "strike_paise", instrument.mapped->key.strike_paise);
    }
    environment.out(line);

    StrategyLatch latch;
    const StrategyReport report =
        StrategyDrill::run(plan, *rest, credentials, *feed, environment.clock(), latch);
    // The exit code is fixed before any output, so that a failure to render a
    // line never hides the outcome.
    const int code = report.outcome == StrategyOutcome::PASS   ? strategy_exit_pass
                     : report.outcome == StrategyOutcome::FAIL ? strategy_exit_failed
                                                               : strategy_exit_manual_action;
    try {
        for (const StrategyStepReport& step : report.steps) {
            environment.out(step.render());
        }
        environment.out(report.render_summary());
    } catch (...) {
        environment.err("strategy report: error=OUT_OF_MEMORY");
    }
    if (code == strategy_exit_manual_action) {
        environment.err("strategy MANUAL_ACTION_REQUIRED: square off or check the position and "
                        "any working order from the dealer terminal now (TPLAT-082 section 2 "
                        "item 10)");
    }
    return code;
}

}  // namespace

int run_strategy_cli(std::span<const std::string_view> args,
                     StrategyEnvironment& environment) noexcept
{
    try {
        return run_cli(args, environment);
    } catch (...) {
        environment.err("strategy refused: error=OUT_OF_MEMORY");
        // An exception can escape only before StrategyDrill::run() (which never
        // throws) or while rendering, which is caught: no order was placed.
        return strategy_exit_setup_failed;
    }
}

}  // namespace live_transport
