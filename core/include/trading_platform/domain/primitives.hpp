#pragma once

// Domain primitives (TPLAT-010).
//
// Value types only: no I/O, no clock reads, no global mutable state, and no
// floating point. Arithmetic that can overflow is checked and reports failure
// through std::optional instead of wrapping. Checks are ordinary runtime code
// that runs in every build mode (ADR-0002 decision 7).
//
// Enum names match the identifiers in the architecture and risk documents
// exactly. Enum numeric values are explicit and must never be changed or
// reused, because they may be journaled (rejection-taxonomy.md section 1).

#include <array>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace trading_platform::domain {

// ---------------------------------------------------------------------------
// Checked 64-bit integer arithmetic
// ---------------------------------------------------------------------------

namespace detail {

inline constexpr std::int64_t i64_max = std::numeric_limits<std::int64_t>::max();
inline constexpr std::int64_t i64_min = std::numeric_limits<std::int64_t>::min();

constexpr std::optional<std::int64_t> checked_add(std::int64_t a, std::int64_t b) noexcept
{
    if ((b > 0 && a > i64_max - b) || (b < 0 && a < i64_min - b)) {
        return std::nullopt;
    }
    return a + b;
}

constexpr std::optional<std::int64_t> checked_sub(std::int64_t a, std::int64_t b) noexcept
{
    if ((b < 0 && a > i64_max + b) || (b > 0 && a < i64_min + b)) {
        return std::nullopt;
    }
    return a - b;
}

constexpr std::optional<std::int64_t> checked_mul(std::int64_t a, std::int64_t b) noexcept
{
    if (a == 0 || b == 0) {
        return std::int64_t{0};
    }
    if (a > 0) {
        if (b > 0 ? a > i64_max / b : b < i64_min / a) {
            return std::nullopt;
        }
    } else {
        if (b > 0 ? a < i64_min / b : a < i64_max / b) {
            return std::nullopt;
        }
    }
    return a * b;
}

constexpr std::optional<std::int64_t> checked_negate(std::int64_t a) noexcept
{
    if (a == i64_min) {
        return std::nullopt;
    }
    return -a;
}

}  // namespace detail

// ---------------------------------------------------------------------------
// Fixed-point decimal: Price and Money
// ---------------------------------------------------------------------------

// Signed decimal with exactly four fractional digits, stored as a 64-bit count
// of 0.0001 units (sub-paise resolution). Tag keeps Price and Money distinct.
// There is no constructor from any arithmetic type: values are created only
// from an explicit unit count or by exact parsing of decimal text.
template <typename Tag> class FixedPoint4 {
  public:
    static constexpr int fractional_digits = 4;
    static constexpr std::int64_t units_per_whole = 10'000;

    static constexpr FixedPoint4 from_units(std::int64_t units) noexcept
    {
        return FixedPoint4{units};
    }

    // Exact parse of "[-]D+[.D{1,4}]" (ASCII digits). More than four
    // fractional digits, signs other than a leading '-', whitespace, exponents,
    // and out-of-range values are rejected. Nothing is ever rounded.
    static constexpr std::optional<FixedPoint4> parse(std::string_view text) noexcept
    {
        const bool negative = !text.empty() && text.front() == '-';
        if (negative) {
            text.remove_prefix(1);
        }
        const std::uint64_t cap = negative ? static_cast<std::uint64_t>(detail::i64_max) + 1u
                                           : static_cast<std::uint64_t>(detail::i64_max);
        std::uint64_t magnitude = 0;
        auto push_digit = [&](std::uint64_t digit) {
            if (magnitude > (cap - digit) / 10u) {
                return false;
            }
            magnitude = magnitude * 10u + digit;
            return true;
        };
        auto is_digit = [](char c) { return c >= '0' && c <= '9'; };

        std::size_t pos = 0;
        std::size_t whole_digits = 0;
        while (pos < text.size() && is_digit(text[pos])) {
            if (!push_digit(static_cast<std::uint64_t>(text[pos] - '0'))) {
                return std::nullopt;
            }
            ++pos;
            ++whole_digits;
        }
        if (whole_digits == 0) {
            return std::nullopt;
        }
        int frac_digits = 0;
        if (pos < text.size() && text[pos] == '.') {
            ++pos;
            while (pos < text.size() && is_digit(text[pos])) {
                if (frac_digits == fractional_digits ||
                    !push_digit(static_cast<std::uint64_t>(text[pos] - '0'))) {
                    return std::nullopt;
                }
                ++pos;
                ++frac_digits;
            }
            if (frac_digits == 0) {
                return std::nullopt;
            }
        }
        if (pos != text.size()) {
            return std::nullopt;
        }
        for (int i = frac_digits; i < fractional_digits; ++i) {
            if (!push_digit(0)) {
                return std::nullopt;
            }
        }
        // Modular conversion (well defined in C++20) maps 2^63 to INT64_MIN.
        return FixedPoint4{negative ? static_cast<std::int64_t>(0u - magnitude)
                                    : static_cast<std::int64_t>(magnitude)};
    }

    constexpr std::int64_t units() const noexcept { return units_; }

    constexpr std::optional<FixedPoint4> checked_add(FixedPoint4 other) const noexcept
    {
        return wrap(detail::checked_add(units_, other.units_));
    }

    constexpr std::optional<FixedPoint4> checked_sub(FixedPoint4 other) const noexcept
    {
        return wrap(detail::checked_sub(units_, other.units_));
    }

    constexpr std::optional<FixedPoint4> checked_negate() const noexcept
    {
        return wrap(detail::checked_negate(units_));
    }

    // Canonical text "[-]W.FFFF" with exactly four fractional digits.
    std::string to_string() const
    {
        const std::uint64_t magnitude = units_ < 0 ? 0u - static_cast<std::uint64_t>(units_)
                                                   : static_cast<std::uint64_t>(units_);
        const auto scale = static_cast<std::uint64_t>(units_per_whole);
        std::string frac = std::to_string(magnitude % scale);
        frac.insert(0, static_cast<std::size_t>(fractional_digits) - frac.size(), '0');
        return (units_ < 0 ? "-" : "") + std::to_string(magnitude / scale) + "." + frac;
    }

    friend constexpr auto operator<=>(const FixedPoint4&, const FixedPoint4&) = default;

  private:
    explicit constexpr FixedPoint4(std::int64_t units) noexcept : units_{units} {}

    static constexpr std::optional<FixedPoint4> wrap(std::optional<std::int64_t> units) noexcept
    {
        if (!units) {
            return std::nullopt;
        }
        return FixedPoint4{*units};
    }

    std::int64_t units_;
};

struct PriceTag;
struct MoneyTag;

// Price per unit of an instrument. May be zero or negative as a value; whether
// a price is acceptable is RMS policy (RMS_MARKET_INVALID, RMS_PRICE_BAND).
using Price = FixedPoint4<PriceTag>;
// Signed monetary amount (notional, PnL) in the same 0.0001 units.
using Money = FixedPoint4<MoneyTag>;

// ---------------------------------------------------------------------------
// Quantity
// ---------------------------------------------------------------------------

// Signed count of shares/contracts. Signed so that net positions can be
// represented; contracts that need a positive order quantity enforce it.
class Quantity {
  public:
    explicit constexpr Quantity(std::int64_t value) noexcept : value_{value} {}
    // No construction from floating point (it would truncate silently).
    template <std::floating_point T> Quantity(T) = delete;

    constexpr std::int64_t value() const noexcept { return value_; }
    constexpr bool is_positive() const noexcept { return value_ > 0; }
    constexpr bool is_zero() const noexcept { return value_ == 0; }
    constexpr bool is_negative() const noexcept { return value_ < 0; }

    constexpr std::optional<Quantity> checked_add(Quantity other) const noexcept
    {
        return wrap(detail::checked_add(value_, other.value_));
    }

    constexpr std::optional<Quantity> checked_sub(Quantity other) const noexcept
    {
        return wrap(detail::checked_sub(value_, other.value_));
    }

    constexpr std::optional<Quantity> checked_negate() const noexcept
    {
        return wrap(detail::checked_negate(value_));
    }

    friend constexpr auto operator<=>(const Quantity&, const Quantity&) = default;

  private:
    static constexpr std::optional<Quantity> wrap(std::optional<std::int64_t> value) noexcept
    {
        if (!value) {
            return std::nullopt;
        }
        return Quantity{*value};
    }

    std::int64_t value_;
};

// Notional value price x quantity, or nullopt on overflow.
constexpr std::optional<Money> checked_notional(Price price, Quantity quantity) noexcept
{
    const auto units = detail::checked_mul(price.units(), quantity.value());
    if (!units) {
        return std::nullopt;
    }
    return Money::from_units(*units);
}

// ---------------------------------------------------------------------------
// Strongly typed identifiers
// ---------------------------------------------------------------------------

// Opaque 64-bit identifier. Zero is reserved as "not set" and is rejected by
// contract factories. Distinct tags are distinct, non-convertible types.
template <typename Tag> class Id {
  public:
    explicit constexpr Id(std::uint64_t value) noexcept : value_{value} {}
    // No construction from floating point (it would truncate silently).
    template <std::floating_point T> Id(T) = delete;

    constexpr std::uint64_t value() const noexcept { return value_; }
    constexpr bool is_valid() const noexcept { return value_ != 0; }

    friend constexpr auto operator<=>(const Id&, const Id&) = default;

  private:
    std::uint64_t value_;
};

struct InstrumentIdTag;
struct OrderIdTag;
struct IntentIdTag;
struct StrategyIdTag;
struct RiskDecisionIdTag;
struct ContractIdTag;
struct ProducerIdTag;

// Numeric instrument key. Its mapping to a venue instrument token is
// CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION.
using InstrumentId = Id<InstrumentIdTag>;
// Client order ID, generated once per ExecutionRequest and never reused.
using OrderId = Id<OrderIdTag>;
// Client intent ID (idempotency key of an OrderIntent).
using IntentId = Id<IntentIdTag>;
using StrategyId = Id<StrategyIdTag>;
using RiskDecisionId = Id<RiskDecisionIdTag>;
// Unique ID carried by every contract envelope (component-boundaries.md s1).
using ContractId = Id<ContractIdTag>;
// Identifies the producing component instance.
using ProducerId = Id<ProducerIdTag>;

// Monotonic per-producer sequence number. Zero is "not set"; the first valid
// value is 1. next() fails instead of wrapping.
class SequenceNumber {
  public:
    explicit constexpr SequenceNumber(std::uint64_t value) noexcept : value_{value} {}
    // No construction from floating point (it would truncate silently).
    template <std::floating_point T> SequenceNumber(T) = delete;

    constexpr std::uint64_t value() const noexcept { return value_; }
    constexpr bool is_valid() const noexcept { return value_ != 0; }

    constexpr std::optional<SequenceNumber> next() const noexcept
    {
        if (value_ == std::numeric_limits<std::uint64_t>::max()) {
            return std::nullopt;
        }
        return SequenceNumber{value_ + 1u};
    }

    friend constexpr auto operator<=>(const SequenceNumber&, const SequenceNumber&) = default;

  private:
    std::uint64_t value_;
};

// Kill-switch latch epoch (ADR-0003 D9(c); TPLAT-052). The kill switch moves
// it forward on every trip and every reset; RMS copies the current value into
// each ExecutionRequest, and the send gate refuses a request whose epoch is
// not the current one. Zero is "not set" and is never a current epoch. next()
// fails instead of wrapping. No default constructor: every holder names it.
class KillSwitchEpoch {
  public:
    explicit constexpr KillSwitchEpoch(std::uint64_t value) noexcept : value_{value} {}
    // No construction from floating point (it would truncate silently).
    template <std::floating_point T> KillSwitchEpoch(T) = delete;

    constexpr std::uint64_t value() const noexcept { return value_; }
    constexpr bool is_valid() const noexcept { return value_ != 0; }

    constexpr std::optional<KillSwitchEpoch> next() const noexcept
    {
        if (value_ == std::numeric_limits<std::uint64_t>::max()) {
            return std::nullopt;
        }
        return KillSwitchEpoch{value_ + 1u};
    }

    friend constexpr auto operator<=>(const KillSwitchEpoch&, const KillSwitchEpoch&) = default;

  private:
    std::uint64_t value_;
};

// ---------------------------------------------------------------------------
// Bounded ASCII strings
// ---------------------------------------------------------------------------

// Fixed-capacity text of 1..Capacity printable, non-space ASCII characters
// (0x21-0x7E). Stored inline without heap allocation.
template <typename Tag, std::size_t Capacity> class BoundedString {
  public:
    static constexpr std::size_t capacity = Capacity;

    static constexpr std::optional<BoundedString> create(std::string_view text) noexcept
    {
        if (text.empty() || text.size() > Capacity) {
            return std::nullopt;
        }
        BoundedString result;
        for (std::size_t i = 0; i < text.size(); ++i) {
            const char c = text[i];
            if (c < '!' || c > '~') {
                return std::nullopt;
            }
            result.data_[i] = c;
        }
        result.size_ = text.size();
        return result;
    }

    constexpr std::string_view view() const noexcept { return {data_.data(), size_}; }

    friend constexpr bool operator==(const BoundedString&, const BoundedString&) = default;

  private:
    constexpr BoundedString() noexcept = default;

    std::array<char, Capacity> data_{};
    std::size_t size_ = 0;
};

struct SymbolTag;
struct ExternalOrderIdTag;
struct ConfigVersionTag;
struct RationaleTagTag;

// Human-readable instrument symbol; venue naming is
// CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION.
using Symbol = BoundedString<SymbolTag, 32>;
// Order ID assigned by a venue or simulator; format is
// CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION.
using ExternalOrderId = BoundedString<ExternalOrderIdTag, 64>;
// Risk-configuration version label (risk-limit-schema.md config_version).
using ConfigVersion = BoundedString<ConfigVersionTag, 64>;
// Short strategy rationale tag carried by a StrategyIntent.
using RationaleTag = BoundedString<RationaleTagTag, 32>;

// ---------------------------------------------------------------------------
// Digest
// ---------------------------------------------------------------------------

// 32-byte SHA-256 digest value. This type only carries bytes; hashing is
// implemented by the audit journal (TPLAT-014).
class Sha256Digest {
  public:
    static constexpr std::size_t size = 32;
    using Bytes = std::array<std::uint8_t, size>;

    explicit constexpr Sha256Digest(const Bytes& bytes) noexcept : bytes_{bytes} {}

    static constexpr Sha256Digest zero() noexcept { return Sha256Digest{Bytes{}}; }

    constexpr const Bytes& bytes() const noexcept { return bytes_; }

    constexpr bool is_zero() const noexcept
    {
        for (const std::uint8_t b : bytes_) {
            if (b != 0) {
                return false;
            }
        }
        return true;
    }

    friend constexpr bool operator==(const Sha256Digest&, const Sha256Digest&) = default;

  private:
    Bytes bytes_;
};

// ---------------------------------------------------------------------------
// Time
// ---------------------------------------------------------------------------

// Signed span of nanoseconds.
class Duration {
  public:
    explicit constexpr Duration(std::int64_t nanoseconds) noexcept : nanoseconds_{nanoseconds} {}
    // No construction from floating point (it would truncate silently).
    template <std::floating_point T> Duration(T) = delete;

    constexpr std::int64_t nanoseconds() const noexcept { return nanoseconds_; }
    constexpr bool is_negative() const noexcept { return nanoseconds_ < 0; }

    constexpr std::optional<Duration> checked_add(Duration other) const noexcept
    {
        const auto sum = detail::checked_add(nanoseconds_, other.nanoseconds_);
        if (!sum) {
            return std::nullopt;
        }
        return Duration{*sum};
    }

    friend constexpr auto operator<=>(const Duration&, const Duration&) = default;

  private:
    std::int64_t nanoseconds_;
};

// Point in time as nanoseconds since the Unix epoch, UTC. Values come only
// from an injected clock (TPLAT-011) or from input data; this header never
// reads a system clock.
class Timestamp {
  public:
    explicit constexpr Timestamp(std::int64_t nanoseconds_since_epoch) noexcept
        : nanoseconds_{nanoseconds_since_epoch}
    {
    }
    // No construction from floating point (it would truncate silently).
    template <std::floating_point T> Timestamp(T) = delete;

    constexpr std::int64_t nanoseconds_since_epoch() const noexcept { return nanoseconds_; }

    constexpr std::optional<Timestamp> checked_add(Duration d) const noexcept
    {
        const auto sum = detail::checked_add(nanoseconds_, d.nanoseconds());
        if (!sum) {
            return std::nullopt;
        }
        return Timestamp{*sum};
    }

    // this - earlier, or nullopt on overflow.
    constexpr std::optional<Duration> checked_since(Timestamp earlier) const noexcept
    {
        const auto diff = detail::checked_sub(nanoseconds_, earlier.nanoseconds_);
        if (!diff) {
            return std::nullopt;
        }
        return Duration{*diff};
    }

    friend constexpr auto operator<=>(const Timestamp&, const Timestamp&) = default;

  private:
    std::int64_t nanoseconds_;
};

// ---------------------------------------------------------------------------
// Enumerations
// ---------------------------------------------------------------------------

enum class Side : std::uint8_t {
    BUY = 0,
    SELL = 1,
};

inline constexpr std::array<Side, 2> all_sides{Side::BUY, Side::SELL};

constexpr std::string_view to_string(Side v) noexcept
{
    switch (v) {
    case Side::BUY:
        return "BUY";
    case Side::SELL:
        return "SELL";
    }
    return "INVALID";
}

enum class OrderType : std::uint8_t {
    LIMIT = 0,
    MARKET = 1,
};

inline constexpr std::array<OrderType, 2> all_order_types{OrderType::LIMIT, OrderType::MARKET};

constexpr std::string_view to_string(OrderType v) noexcept
{
    switch (v) {
    case OrderType::LIMIT:
        return "LIMIT";
    case OrderType::MARKET:
        return "MARKET";
    }
    return "INVALID";
}

enum class TimeInForce : std::uint8_t {
    DAY = 0,
    IOC = 1,
    GTC = 2,
};

inline constexpr std::array<TimeInForce, 3> all_times_in_force{TimeInForce::DAY, TimeInForce::IOC,
                                                               TimeInForce::GTC};

constexpr std::string_view to_string(TimeInForce v) noexcept
{
    switch (v) {
    case TimeInForce::DAY:
        return "DAY";
    case TimeInForce::IOC:
        return "IOC";
    case TimeInForce::GTC:
        return "GTC";
    }
    return "INVALID";
}

enum class RiskDecisionType : std::uint8_t {
    APPROVED = 0,
    REJECTED = 1,
};

inline constexpr std::array<RiskDecisionType, 2> all_risk_decision_types{
    RiskDecisionType::APPROVED, RiskDecisionType::REJECTED};

constexpr std::string_view to_string(RiskDecisionType v) noexcept
{
    switch (v) {
    case RiskDecisionType::APPROVED:
        return "APPROVED";
    case RiskDecisionType::REJECTED:
        return "REJECTED";
    }
    return "INVALID";
}

// Order lifecycle states, in the order of order-state-machine.md section 1.
enum class OrderState : std::uint8_t {
    INTENT_RECEIVED = 0,
    RMS_REJECTED = 1,
    RISK_APPROVED = 2,
    SUBMISSION_PENDING = 3,
    SUBMITTED_UNKNOWN = 4,
    ACKNOWLEDGED = 5,
    PARTIALLY_FILLED = 6,
    FILLED = 7,
    REJECTED = 8,
    CANCEL_REQUESTED = 9,
    CANCEL_PENDING = 10,
    CANCELLED = 11,
    EXPIRED = 12,
    RECONCILIATION_REQUIRED = 13,
};

inline constexpr std::array<OrderState, 14> all_order_states{
    OrderState::INTENT_RECEIVED,   OrderState::RMS_REJECTED,
    OrderState::RISK_APPROVED,     OrderState::SUBMISSION_PENDING,
    OrderState::SUBMITTED_UNKNOWN, OrderState::ACKNOWLEDGED,
    OrderState::PARTIALLY_FILLED,  OrderState::FILLED,
    OrderState::REJECTED,          OrderState::CANCEL_REQUESTED,
    OrderState::CANCEL_PENDING,    OrderState::CANCELLED,
    OrderState::EXPIRED,           OrderState::RECONCILIATION_REQUIRED,
};

constexpr std::string_view to_string(OrderState v) noexcept
{
    switch (v) {
    case OrderState::INTENT_RECEIVED:
        return "INTENT_RECEIVED";
    case OrderState::RMS_REJECTED:
        return "RMS_REJECTED";
    case OrderState::RISK_APPROVED:
        return "RISK_APPROVED";
    case OrderState::SUBMISSION_PENDING:
        return "SUBMISSION_PENDING";
    case OrderState::SUBMITTED_UNKNOWN:
        return "SUBMITTED_UNKNOWN";
    case OrderState::ACKNOWLEDGED:
        return "ACKNOWLEDGED";
    case OrderState::PARTIALLY_FILLED:
        return "PARTIALLY_FILLED";
    case OrderState::FILLED:
        return "FILLED";
    case OrderState::REJECTED:
        return "REJECTED";
    case OrderState::CANCEL_REQUESTED:
        return "CANCEL_REQUESTED";
    case OrderState::CANCEL_PENDING:
        return "CANCEL_PENDING";
    case OrderState::CANCELLED:
        return "CANCELLED";
    case OrderState::EXPIRED:
        return "EXPIRED";
    case OrderState::RECONCILIATION_REQUIRED:
        return "RECONCILIATION_REQUIRED";
    }
    return "INVALID";
}

// "Terminal" column of order-state-machine.md section 1. Descriptive data
// only; transition logic belongs to TPLAT-012.
constexpr bool is_terminal(OrderState v) noexcept
{
    switch (v) {
    case OrderState::RMS_REJECTED:
    case OrderState::FILLED:
    case OrderState::REJECTED:
    case OrderState::CANCELLED:
    case OrderState::EXPIRED:
        return true;
    case OrderState::INTENT_RECEIVED:
    case OrderState::RISK_APPROVED:
    case OrderState::SUBMISSION_PENDING:
    case OrderState::SUBMITTED_UNKNOWN:
    case OrderState::ACKNOWLEDGED:
    case OrderState::PARTIALLY_FILLED:
    case OrderState::CANCEL_REQUESTED:
    case OrderState::CANCEL_PENDING:
    case OrderState::RECONCILIATION_REQUIRED:
        return false;
    }
    return false;
}

// Global trading states, in the order of trading-state-machine.md section 1.
//
// LIMITED_LIVE and LIVE are FUTURE MODES: not implemented and not authorized.
// They exist only so this enum mirrors the documented state set. No code may
// transition to them until a dedicated human-approved ticket after Phase 4.
enum class GlobalTradingState : std::uint8_t {
    BOOT = 0,
    SELF_TEST = 1,
    DATA_WARMUP = 2,
    REPLAY = 3,
    PAPER = 4,
    SHADOW = 5,
    LIMITED_LIVE = 6,  // Future only; not authorized.
    LIVE = 7,          // Future only; not authorized.
    HALTED = 8,
    RECONCILING = 9,
    DISABLED = 10,
};

inline constexpr std::array<GlobalTradingState, 11> all_global_trading_states{
    GlobalTradingState::BOOT,         GlobalTradingState::SELF_TEST,
    GlobalTradingState::DATA_WARMUP,  GlobalTradingState::REPLAY,
    GlobalTradingState::PAPER,        GlobalTradingState::SHADOW,
    GlobalTradingState::LIMITED_LIVE, GlobalTradingState::LIVE,
    GlobalTradingState::HALTED,       GlobalTradingState::RECONCILING,
    GlobalTradingState::DISABLED,
};

constexpr std::string_view to_string(GlobalTradingState v) noexcept
{
    switch (v) {
    case GlobalTradingState::BOOT:
        return "BOOT";
    case GlobalTradingState::SELF_TEST:
        return "SELF_TEST";
    case GlobalTradingState::DATA_WARMUP:
        return "DATA_WARMUP";
    case GlobalTradingState::REPLAY:
        return "REPLAY";
    case GlobalTradingState::PAPER:
        return "PAPER";
    case GlobalTradingState::SHADOW:
        return "SHADOW";
    case GlobalTradingState::LIMITED_LIVE:
        return "LIMITED_LIVE";
    case GlobalTradingState::LIVE:
        return "LIVE";
    case GlobalTradingState::HALTED:
        return "HALTED";
    case GlobalTradingState::RECONCILING:
        return "RECONCILING";
    case GlobalTradingState::DISABLED:
        return "DISABLED";
    }
    return "INVALID";
}

// True for the documented future-only, unauthorized modes.
constexpr bool is_future_unauthorized(GlobalTradingState v) noexcept
{
    return v == GlobalTradingState::LIMITED_LIVE || v == GlobalTradingState::LIVE;
}

// Stable RMS rejection codes, in the order of rejection-taxonomy.md section 2.
enum class RejectionCode : std::uint8_t {
    RMS_TRADING_DISABLED = 0,
    RMS_KILL_SWITCH = 1,
    RMS_INSTRUMENT_DENIED = 2,
    RMS_MARKET_STALE = 3,
    RMS_MARKET_INVALID = 4,
    RMS_PRICE_BAND = 5,
    RMS_ORDER_SIZE = 6,
    RMS_NOTIONAL_LIMIT = 7,
    RMS_OPEN_ORDER_LIMIT = 8,
    RMS_ORDER_RATE = 9,
    RMS_POSITION_LIMIT = 10,
    RMS_EXPOSURE_LIMIT = 11,
    RMS_DAILY_LOSS = 12,
    RMS_DRAWDOWN = 13,
    RMS_MARGIN = 14,
    RMS_DUPLICATE_INTENT = 15,
    RMS_DUPLICATE_ORDER = 16,
    RMS_EXECUTION_DEGRADED = 17,
    RMS_AUDIT_UNAVAILABLE = 18,
    RMS_RECONCILIATION_REQUIRED = 19,
    RMS_CONFIG_INVALID = 20,
    RMS_TIME_UNRELIABLE = 21,
};

inline constexpr std::array<RejectionCode, 22> all_rejection_codes{
    RejectionCode::RMS_TRADING_DISABLED,
    RejectionCode::RMS_KILL_SWITCH,
    RejectionCode::RMS_INSTRUMENT_DENIED,
    RejectionCode::RMS_MARKET_STALE,
    RejectionCode::RMS_MARKET_INVALID,
    RejectionCode::RMS_PRICE_BAND,
    RejectionCode::RMS_ORDER_SIZE,
    RejectionCode::RMS_NOTIONAL_LIMIT,
    RejectionCode::RMS_OPEN_ORDER_LIMIT,
    RejectionCode::RMS_ORDER_RATE,
    RejectionCode::RMS_POSITION_LIMIT,
    RejectionCode::RMS_EXPOSURE_LIMIT,
    RejectionCode::RMS_DAILY_LOSS,
    RejectionCode::RMS_DRAWDOWN,
    RejectionCode::RMS_MARGIN,
    RejectionCode::RMS_DUPLICATE_INTENT,
    RejectionCode::RMS_DUPLICATE_ORDER,
    RejectionCode::RMS_EXECUTION_DEGRADED,
    RejectionCode::RMS_AUDIT_UNAVAILABLE,
    RejectionCode::RMS_RECONCILIATION_REQUIRED,
    RejectionCode::RMS_CONFIG_INVALID,
    RejectionCode::RMS_TIME_UNRELIABLE,
};

constexpr std::string_view to_string(RejectionCode v) noexcept
{
    switch (v) {
    case RejectionCode::RMS_TRADING_DISABLED:
        return "RMS_TRADING_DISABLED";
    case RejectionCode::RMS_KILL_SWITCH:
        return "RMS_KILL_SWITCH";
    case RejectionCode::RMS_INSTRUMENT_DENIED:
        return "RMS_INSTRUMENT_DENIED";
    case RejectionCode::RMS_MARKET_STALE:
        return "RMS_MARKET_STALE";
    case RejectionCode::RMS_MARKET_INVALID:
        return "RMS_MARKET_INVALID";
    case RejectionCode::RMS_PRICE_BAND:
        return "RMS_PRICE_BAND";
    case RejectionCode::RMS_ORDER_SIZE:
        return "RMS_ORDER_SIZE";
    case RejectionCode::RMS_NOTIONAL_LIMIT:
        return "RMS_NOTIONAL_LIMIT";
    case RejectionCode::RMS_OPEN_ORDER_LIMIT:
        return "RMS_OPEN_ORDER_LIMIT";
    case RejectionCode::RMS_ORDER_RATE:
        return "RMS_ORDER_RATE";
    case RejectionCode::RMS_POSITION_LIMIT:
        return "RMS_POSITION_LIMIT";
    case RejectionCode::RMS_EXPOSURE_LIMIT:
        return "RMS_EXPOSURE_LIMIT";
    case RejectionCode::RMS_DAILY_LOSS:
        return "RMS_DAILY_LOSS";
    case RejectionCode::RMS_DRAWDOWN:
        return "RMS_DRAWDOWN";
    case RejectionCode::RMS_MARGIN:
        return "RMS_MARGIN";
    case RejectionCode::RMS_DUPLICATE_INTENT:
        return "RMS_DUPLICATE_INTENT";
    case RejectionCode::RMS_DUPLICATE_ORDER:
        return "RMS_DUPLICATE_ORDER";
    case RejectionCode::RMS_EXECUTION_DEGRADED:
        return "RMS_EXECUTION_DEGRADED";
    case RejectionCode::RMS_AUDIT_UNAVAILABLE:
        return "RMS_AUDIT_UNAVAILABLE";
    case RejectionCode::RMS_RECONCILIATION_REQUIRED:
        return "RMS_RECONCILIATION_REQUIRED";
    case RejectionCode::RMS_CONFIG_INVALID:
        return "RMS_CONFIG_INVALID";
    case RejectionCode::RMS_TIME_UNRELIABLE:
        return "RMS_TIME_UNRELIABLE";
    }
    return "INVALID";
}

// Each enumeration table lists every enumerator exactly once, in numeric order.
namespace detail {

template <typename Enum, std::size_t N>
constexpr bool is_dense_table(const std::array<Enum, N>& table) noexcept
{
    for (std::size_t i = 0; i < N; ++i) {
        if (static_cast<std::size_t>(table[i]) != i) {
            return false;
        }
    }
    return true;
}

}  // namespace detail

static_assert(detail::is_dense_table(all_sides));
static_assert(detail::is_dense_table(all_order_types));
static_assert(detail::is_dense_table(all_times_in_force));
static_assert(detail::is_dense_table(all_risk_decision_types));
static_assert(detail::is_dense_table(all_order_states));
static_assert(detail::is_dense_table(all_global_trading_states));
static_assert(detail::is_dense_table(all_rejection_codes));

}  // namespace trading_platform::domain
