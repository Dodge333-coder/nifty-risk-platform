#pragma once

// Risk-config loader and validator (TPLAT-021; risk-limit-schema.md;
// rms-invariants.md INV-04; trading-state-machine.md section 2).
//
// parse_risk_config() turns config text into a RiskConfig and checks it
// against a ConfigApprovalRecord. activate_risk_config() re-checks the result
// and refuses it before its approval time or effective time. Both are pure:
// no I/O and no clock reads. The caller reads the text through a config
// source port and passes a clock reading (component-boundaries.md section 4).
// A config is never partly accepted and a missing value never becomes a
// default; any failure leaves the system DISABLED (the caller applies
// BOOT_FAILED or SELF_TEST_FAILED to the TradingStateMachine).
//
// Text format (strict; every rule is checked, the first problem wins):
//
//   - At most max_config_text_bytes bytes of printable ASCII (0x20-0x7E) and
//     LF. No CR, tab, or other byte. Every line, including the last, ends
//     with LF.
//   - A line is empty, a comment (first character '#'), or `key = value`: the
//     key from column 1 ([a-z0-9_]+), exactly one space, '=', exactly one
//     space, and a non-empty value with no leading or trailing space. Anything
//     else (sections, indentation, inline comments) is MALFORMED_LINE.
//   - Every key of all_config_keys appears exactly once; any other key is
//     UNKNOWN_KEY, including every schema section this build does not support
//     (per-strategy, per-underlying, per-instrument, session, emergency).
//   - Integers are unsigned decimal digits without sign or leading zeros.
//     Money values use Money::parse (at most four fractional digits).
//     `_ms` durations are whole milliseconds. Enum values are the upper-case
//     names (PAPER, SHADOW; LIMIT, MARKET; HALT, REDUCE_ONLY).
//   - Lists are `[]` or `[a, b, c]`: items separated by ", ", no spaces
//     inside the brackets, no repeated items.
//   - checksum is 64 lower-case hex digits: compute_config_checksum() of the
//     parsed config.
//   - effective_from is `YYYY-MM-DDTHH:MM:SSZ` (UTC; no offset, no fraction).
//
// After the text, the approval record: author and approver must differ,
// ignoring ASCII case (the two-person rule). Then the content, in order: every
// key present; schema_version is risk_config_schema_version;
// max_net_exposure <= max_gross_exposure and max_order_quantity >=
// min_order_quantity; allowed_modes is exactly [mode]; the RiskEngine check
// (validate_risk_config: bounds, checksum, and version and checksum equal to
// the approval record); change_record_id equal to the approval record's.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/rms/risk_config.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>

namespace trading_platform::rms {

inline constexpr std::size_t max_config_text_bytes = 65'536;

// ---------------------------------------------------------------------------
// Keys
// ---------------------------------------------------------------------------

// Every key of the text format, in canonical order. Numeric values are
// journaled in CONFIG_LIFECYCLE records; never change or reuse them.
enum class ConfigKey : std::uint8_t {
    SCHEMA_VERSION = 0,
    CONFIG_VERSION = 1,
    CHECKSUM = 2,
    MODE = 3,
    EFFECTIVE_FROM = 4,
    CHANGE_RECORD_ID = 5,
    ALLOWED_MODES = 6,
    ALLOWED_INSTRUMENTS = 7,
    ALLOWED_STRATEGIES = 8,
    ALLOWED_ORDER_TYPES = 9,
    MAX_MARKET_DATA_AGE_MS = 10,
    MAX_PRICE_DEVIATION_BPS = 11,
    MIN_ORDER_QUANTITY = 12,
    MAX_ORDER_QUANTITY = 13,
    LOT_SIZE = 14,
    MAX_ORDER_NOTIONAL = 15,
    MAX_OPEN_ORDERS = 16,
    MAX_ORDERS_PER_WINDOW = 17,
    ORDER_RATE_WINDOW_MS = 18,
    MAX_POSITION = 19,
    MAX_GROSS_EXPOSURE = 20,
    MAX_NET_EXPOSURE = 21,
    MAX_DAILY_LOSS = 22,
    MAX_DRAWDOWN = 23,
    LOSS_BREACH_POLICY = 24,
    MIN_MARGIN_BUFFER = 25,
    DECISION_TTL_MS = 26,
};

inline constexpr std::array<ConfigKey, 27> all_config_keys{
    ConfigKey::SCHEMA_VERSION,
    ConfigKey::CONFIG_VERSION,
    ConfigKey::CHECKSUM,
    ConfigKey::MODE,
    ConfigKey::EFFECTIVE_FROM,
    ConfigKey::CHANGE_RECORD_ID,
    ConfigKey::ALLOWED_MODES,
    ConfigKey::ALLOWED_INSTRUMENTS,
    ConfigKey::ALLOWED_STRATEGIES,
    ConfigKey::ALLOWED_ORDER_TYPES,
    ConfigKey::MAX_MARKET_DATA_AGE_MS,
    ConfigKey::MAX_PRICE_DEVIATION_BPS,
    ConfigKey::MIN_ORDER_QUANTITY,
    ConfigKey::MAX_ORDER_QUANTITY,
    ConfigKey::LOT_SIZE,
    ConfigKey::MAX_ORDER_NOTIONAL,
    ConfigKey::MAX_OPEN_ORDERS,
    ConfigKey::MAX_ORDERS_PER_WINDOW,
    ConfigKey::ORDER_RATE_WINDOW_MS,
    ConfigKey::MAX_POSITION,
    ConfigKey::MAX_GROSS_EXPOSURE,
    ConfigKey::MAX_NET_EXPOSURE,
    ConfigKey::MAX_DAILY_LOSS,
    ConfigKey::MAX_DRAWDOWN,
    ConfigKey::LOSS_BREACH_POLICY,
    ConfigKey::MIN_MARGIN_BUFFER,
    ConfigKey::DECISION_TTL_MS,
};

// The key as written in the text.
constexpr std::string_view config_key_text(ConfigKey v) noexcept
{
    switch (v) {
    case ConfigKey::SCHEMA_VERSION:
        return "schema_version";
    case ConfigKey::CONFIG_VERSION:
        return "config_version";
    case ConfigKey::CHECKSUM:
        return "checksum";
    case ConfigKey::MODE:
        return "mode";
    case ConfigKey::EFFECTIVE_FROM:
        return "effective_from";
    case ConfigKey::CHANGE_RECORD_ID:
        return "change_record_id";
    case ConfigKey::ALLOWED_MODES:
        return "allowed_modes";
    case ConfigKey::ALLOWED_INSTRUMENTS:
        return "allowed_instruments";
    case ConfigKey::ALLOWED_STRATEGIES:
        return "allowed_strategies";
    case ConfigKey::ALLOWED_ORDER_TYPES:
        return "allowed_order_types";
    case ConfigKey::MAX_MARKET_DATA_AGE_MS:
        return "max_market_data_age_ms";
    case ConfigKey::MAX_PRICE_DEVIATION_BPS:
        return "max_price_deviation_bps";
    case ConfigKey::MIN_ORDER_QUANTITY:
        return "min_order_quantity";
    case ConfigKey::MAX_ORDER_QUANTITY:
        return "max_order_quantity";
    case ConfigKey::LOT_SIZE:
        return "lot_size";
    case ConfigKey::MAX_ORDER_NOTIONAL:
        return "max_order_notional";
    case ConfigKey::MAX_OPEN_ORDERS:
        return "max_open_orders";
    case ConfigKey::MAX_ORDERS_PER_WINDOW:
        return "max_orders_per_window";
    case ConfigKey::ORDER_RATE_WINDOW_MS:
        return "order_rate_window_ms";
    case ConfigKey::MAX_POSITION:
        return "max_position";
    case ConfigKey::MAX_GROSS_EXPOSURE:
        return "max_gross_exposure";
    case ConfigKey::MAX_NET_EXPOSURE:
        return "max_net_exposure";
    case ConfigKey::MAX_DAILY_LOSS:
        return "max_daily_loss";
    case ConfigKey::MAX_DRAWDOWN:
        return "max_drawdown";
    case ConfigKey::LOSS_BREACH_POLICY:
        return "loss_breach_policy";
    case ConfigKey::MIN_MARGIN_BUFFER:
        return "min_margin_buffer";
    case ConfigKey::DECISION_TTL_MS:
        return "decision_ttl_ms";
    }
    return "INVALID";
}

// ---------------------------------------------------------------------------
// Errors and results
// ---------------------------------------------------------------------------

// Why a config was refused. Numeric values are journaled in CONFIG_LIFECYCLE
// records; never change or reuse them.
enum class ConfigLoadError : std::uint8_t {
    // Text (lifecycle stage LOAD).
    TEXT_TOO_LARGE = 0,       // More than max_config_text_bytes bytes.
    INVALID_CHARACTER = 1,    // A byte other than 0x20-0x7E and LF.
    INVALID_LINE_ENDING = 2,  // A CR, or a last line without LF.
    MALFORMED_LINE = 3,       // Not empty, a comment, or `key = value`.
    UNKNOWN_KEY = 4,
    DUPLICATE_KEY = 5,
    MALFORMED_VALUE = 6,  // The value does not parse for its key.
    // Content and approval (stage VALIDATION).
    MISSING_FIELD = 7,
    UNSUPPORTED_SCHEMA_VERSION = 8,
    OUT_OF_RANGE = 9,                 // A structural bound or an arithmetic limit.
    HIERARCHY_VIOLATION = 10,         // A child limit exceeds its parent.
    MODE_MISMATCH = 11,               // allowed_modes is not exactly [mode].
    CHECKSUM_MISMATCH = 12,           // checksum differs from the content's checksum.
    CHECKSUM_UNAVAILABLE = 13,        // The checksum could not be computed.
    SELF_APPROVAL = 14,               // The approval's author and approver are the same.
    NOT_APPROVED = 15,                // Version, checksum, or change record differs.
    INCONSISTENT_LOADED_CONFIG = 16,  // Activation: record or effective time edited.
    // Activation (stage ACTIVATION).
    NOT_YET_APPROVED = 17,   // The clock reading is before approved_at.
    NOT_YET_EFFECTIVE = 18,  // The clock reading is before effective_from.
    RESOURCE_EXHAUSTED = 19,
};

inline constexpr std::array<ConfigLoadError, 20> all_config_load_errors{
    ConfigLoadError::TEXT_TOO_LARGE,
    ConfigLoadError::INVALID_CHARACTER,
    ConfigLoadError::INVALID_LINE_ENDING,
    ConfigLoadError::MALFORMED_LINE,
    ConfigLoadError::UNKNOWN_KEY,
    ConfigLoadError::DUPLICATE_KEY,
    ConfigLoadError::MALFORMED_VALUE,
    ConfigLoadError::MISSING_FIELD,
    ConfigLoadError::UNSUPPORTED_SCHEMA_VERSION,
    ConfigLoadError::OUT_OF_RANGE,
    ConfigLoadError::HIERARCHY_VIOLATION,
    ConfigLoadError::MODE_MISMATCH,
    ConfigLoadError::CHECKSUM_MISMATCH,
    ConfigLoadError::CHECKSUM_UNAVAILABLE,
    ConfigLoadError::SELF_APPROVAL,
    ConfigLoadError::NOT_APPROVED,
    ConfigLoadError::INCONSISTENT_LOADED_CONFIG,
    ConfigLoadError::NOT_YET_APPROVED,
    ConfigLoadError::NOT_YET_EFFECTIVE,
    ConfigLoadError::RESOURCE_EXHAUSTED,
};

constexpr std::string_view to_string(ConfigLoadError v) noexcept
{
    switch (v) {
    case ConfigLoadError::TEXT_TOO_LARGE:
        return "TEXT_TOO_LARGE";
    case ConfigLoadError::INVALID_CHARACTER:
        return "INVALID_CHARACTER";
    case ConfigLoadError::INVALID_LINE_ENDING:
        return "INVALID_LINE_ENDING";
    case ConfigLoadError::MALFORMED_LINE:
        return "MALFORMED_LINE";
    case ConfigLoadError::UNKNOWN_KEY:
        return "UNKNOWN_KEY";
    case ConfigLoadError::DUPLICATE_KEY:
        return "DUPLICATE_KEY";
    case ConfigLoadError::MALFORMED_VALUE:
        return "MALFORMED_VALUE";
    case ConfigLoadError::MISSING_FIELD:
        return "MISSING_FIELD";
    case ConfigLoadError::UNSUPPORTED_SCHEMA_VERSION:
        return "UNSUPPORTED_SCHEMA_VERSION";
    case ConfigLoadError::OUT_OF_RANGE:
        return "OUT_OF_RANGE";
    case ConfigLoadError::HIERARCHY_VIOLATION:
        return "HIERARCHY_VIOLATION";
    case ConfigLoadError::MODE_MISMATCH:
        return "MODE_MISMATCH";
    case ConfigLoadError::CHECKSUM_MISMATCH:
        return "CHECKSUM_MISMATCH";
    case ConfigLoadError::CHECKSUM_UNAVAILABLE:
        return "CHECKSUM_UNAVAILABLE";
    case ConfigLoadError::SELF_APPROVAL:
        return "SELF_APPROVAL";
    case ConfigLoadError::NOT_APPROVED:
        return "NOT_APPROVED";
    case ConfigLoadError::INCONSISTENT_LOADED_CONFIG:
        return "INCONSISTENT_LOADED_CONFIG";
    case ConfigLoadError::NOT_YET_APPROVED:
        return "NOT_YET_APPROVED";
    case ConfigLoadError::NOT_YET_EFFECTIVE:
        return "NOT_YET_EFFECTIVE";
    case ConfigLoadError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    }
    return "INVALID";
}

// The lifecycle stage a parse_risk_config() failure belongs to: LOAD for a
// text error (and RESOURCE_EXHAUSTED), VALIDATION otherwise.
constexpr audit::ConfigLifecycleStage parse_failure_stage(ConfigLoadError v) noexcept
{
    return static_cast<std::uint8_t>(v) <=
                       static_cast<std::uint8_t>(ConfigLoadError::MALFORMED_VALUE) ||
                   v == ConfigLoadError::RESOURCE_EXHAUSTED
               ? audit::ConfigLifecycleStage::LOAD
               : audit::ConfigLifecycleStage::VALIDATION;
}

// What failed and where: the 1-based line of the text (0 when the problem is
// not on one line, or on activation) and the key concerned, if any.
struct ConfigLoadFailure {
    ConfigLoadError error;
    std::uint32_t line;
    std::optional<ConfigKey> key;

    friend constexpr bool operator==(const ConfigLoadFailure&, const ConfigLoadFailure&) = default;
};

// Either a value or a ConfigLoadFailure. Reading the wrong alternative is a
// programming error and aborts in every build mode; check has_value() first.
template <typename T> class [[nodiscard]] ConfigResult {
  public:
    ConfigResult(T value) : state_{std::move(value)} {}
    ConfigResult(ConfigLoadFailure failure) noexcept : state_{failure} {}

    bool has_value() const noexcept { return std::holds_alternative<T>(state_); }

    const T& value() const&
    {
        const T* v = std::get_if<T>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    T value() &&
    {
        T* v = std::get_if<T>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return std::move(*v);
    }

    const ConfigLoadFailure& failure() const
    {
        const ConfigLoadFailure* f = std::get_if<ConfigLoadFailure>(&state_);
        if (f == nullptr) {
            std::abort();
        }
        return *f;
    }

  private:
    std::variant<T, ConfigLoadFailure> state_;
};

// ---------------------------------------------------------------------------
// Approval record and loaded config
// ---------------------------------------------------------------------------

struct ApprovalIdentityTag;

// A person or role in an approval record: 1-64 printable, non-space ASCII
// characters.
using ApprovalIdentity = domain::BoundedString<ApprovalIdentityTag, 64>;

// The human approval of one config version (risk-limit-schema.md section 1,
// "Approved"). Supplied with the text; agents may not create approvals.
struct ConfigApprovalRecord {
    domain::ConfigVersion version;
    domain::Sha256Digest checksum;
    ChangeRecordId change_record_id;
    ApprovalIdentity author;
    ApprovalIdentity approver;  // Must differ from author, ignoring ASCII case.
    domain::Timestamp approved_at;

    friend bool operator==(const ConfigApprovalRecord&, const ConfigApprovalRecord&) = default;
};

// A config that passed parse_risk_config(). record is {version, checksum}
// of config; effective_from is config.effective_from.
struct LoadedRiskConfig {
    RiskConfig config;
    domain::ConfigRecord record;
    ConfigApprovalRecord approval;
    domain::Timestamp effective_from;

    friend bool operator==(const LoadedRiskConfig&, const LoadedRiskConfig&) = default;
};

// ---------------------------------------------------------------------------
// Loading and activation
// ---------------------------------------------------------------------------

// Parses and validates config text against its approval record (see the
// header comment). Pure and deterministic.
[[nodiscard]] ConfigResult<LoadedRiskConfig>
parse_risk_config(std::string_view text, const ConfigApprovalRecord& approval) noexcept;

// Re-checks `loaded` completely (it is a plain struct and may have been
// edited), then refuses it if current_time is before approval.approved_at
// (NOT_YET_APPROVED) or before effective_from (NOT_YET_EFFECTIVE). A config is
// usable from its effective time exactly. current_time is one reading of the
// caller's injected Clock. Returns the config unchanged. Pure.
[[nodiscard]] ConfigResult<LoadedRiskConfig>
activate_risk_config(const LoadedRiskConfig& loaded, domain::Timestamp current_time) noexcept;

// SHA-256 of the raw text, for the CONFIG_LIFECYCLE record (nullopt only for
// input beyond the FIPS 180-4 length limit). Pure.
[[nodiscard]] std::optional<domain::Sha256Digest>
config_text_sha256(std::string_view text) noexcept;

// The CONFIG_LIFECYCLE record for one parse or activation result: ACCEPTED
// with the parsed config, or REJECTED with the failure's reason, key, and
// line. nullopt only if memory runs out. Pure.
[[nodiscard]] std::optional<audit::ConfigLifecycleRecord>
config_lifecycle_record(audit::ConfigLifecycleStage stage, const domain::Sha256Digest& text_sha256,
                        const ConfigApprovalRecord& approval,
                        const ConfigResult<LoadedRiskConfig>& result) noexcept;

}  // namespace trading_platform::rms
