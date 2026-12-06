#pragma once

// Observability plane: read-only metrics, alerts, and a deterministic text
// snapshot (TPLAT-041; system-context.md section 2, "Observability plane":
// metrics, health, alerts, read-only; must never place, amend, or cancel
// orders; AUD --> OBS).
//
// The collector only observes. It takes typed domain values by const
// reference and journal records read back through the audit_api
// JournalReader port, counts them, and reports alerts to an injected
// AlertSink. It holds no journal writer, no execution port, no trading or
// order state machine, no RMS, and no kill switch, so there is no write path
// to the control plane: nothing here can send, cancel, amend, approve,
// enable, halt, or reset anything (exit criterion; observability_test checks
// it at compile time and by source scan). Alerts are never journaled: the
// journal flows to observability, never back.
//
// What is counted (Metrics below):
//   - RMS: intent evaluations, approvals, rejections, and rejections per
//     RejectionCode (all 22, primary and secondary separately), from
//     observe(RiskDecision) or from RISK_DECISION records decoded with
//     audit::decode_risk_decision. Feed one source per collector, not both,
//     or each decision is counted twice.
//   - Orders: events per OrderEventType.
//   - Market data: events per MarketEventType, feed-sequence gaps and
//     regressions per producer, crossed or locked books built from BEST_BID
//     and BEST_ASK events (bid >= ask, as in adapter_recorded_market_data),
//     market states, staleness against two thresholds (age > threshold), and
//     invalid or crossed states.
//   - Reconciliation: results per status (anything but MATCH counts as
//     MISMATCH) and total discrepancies.
//   - Trading state: transitions, invalid transitions, entries per state,
//     fail-closed triggers per cause, and the current state.
//   - Journal: durable records ingested, records per AuditEventType, the last
//     sequence, sequence anomalies, undecodable RISK_DECISION payloads, read
//     failures, and kill-switch records (ALERT, OPERATOR_ACTION, and
//     TRADING_STATE_TRANSITION). The kill switch owns those payload formats
//     and this component may not link it, so they are counted by type only.
//   - Emergency records: reported by the caller with observe_emergency_record
//     (the secondary sink lives in kill_switch, which is not linked here).
//
// Time: no clock is read. Every alert carries the timestamp of the event
// that raised it. Same inputs in the same order give the same metrics,
// alerts, and snapshot text.
//
// Every member is noexcept. Counters saturate at 2^64 - 1 (counted in
// counter_saturations). Allocation failure is counted in internal_failures
// and the observation is otherwise skipped. Single-threaded; not thread-safe.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace trading_platform::observability {

// ---------------------------------------------------------------------------
// Alerts
// ---------------------------------------------------------------------------

enum class AlertSeverity : std::uint8_t {
    INFO = 0,
    WARNING = 1,
    ERROR = 2,
    CRITICAL = 3,
};

inline constexpr std::array<AlertSeverity, 4> all_alert_severities{
    AlertSeverity::INFO, AlertSeverity::WARNING, AlertSeverity::ERROR, AlertSeverity::CRITICAL};

constexpr std::string_view to_string(AlertSeverity v) noexcept
{
    switch (v) {
    case AlertSeverity::INFO:
        return "INFO";
    case AlertSeverity::WARNING:
        return "WARNING";
    case AlertSeverity::ERROR:
        return "ERROR";
    case AlertSeverity::CRITICAL:
        return "CRITICAL";
    }
    return "INVALID";
}

// What an alert reports. The severity of each kind is fixed (severity_of).
enum class AlertKind : std::uint8_t {
    TRADING_STATE_CHANGED = 0,        // INFO: applied transition to a new state.
    TRADING_HALTED = 1,               // CRITICAL: a transition ended in HALTED.
    TRADING_DISABLED = 2,             // CRITICAL: a transition ended in DISABLED.
    TRADING_TRANSITION_INVALID = 3,   // CRITICAL: the machine rejected an input.
    FUTURE_MODE_OBSERVED = 4,         // CRITICAL: LIMITED_LIVE or LIVE seen.
    RECONCILIATION_MISMATCH = 5,      // CRITICAL
    MARKET_DATA_STALE_WARNING = 6,    // WARNING: age > stale_warning_age.
    MARKET_DATA_STALE_ERROR = 7,      // ERROR: age > stale_error_age.
    MARKET_DATA_INVALID = 8,          // ERROR: invalid price or out of sequence.
    MARKET_BOOK_CROSSED = 9,          // WARNING: bid >= ask.
    MARKET_SEQUENCE_ANOMALY = 10,     // WARNING: feed-sequence gap or regression.
    ORDER_STATE_UNKNOWN = 11,         // ERROR: SEND_UNKNOWN order event.
    JOURNAL_SEQUENCE_ANOMALY = 12,    // CRITICAL: journal gap or regression.
    JOURNAL_RECORD_UNDECODABLE = 13,  // ERROR: bad RISK_DECISION payload or type.
    JOURNAL_READ_FAILED = 14,         // CRITICAL: JournalReader::read_all failed.
    EMERGENCY_RECORD = 15,            // CRITICAL: a record went to the secondary sink.
};

inline constexpr std::array<AlertKind, 16> all_alert_kinds{
    AlertKind::TRADING_STATE_CHANGED,     AlertKind::TRADING_HALTED,
    AlertKind::TRADING_DISABLED,          AlertKind::TRADING_TRANSITION_INVALID,
    AlertKind::FUTURE_MODE_OBSERVED,      AlertKind::RECONCILIATION_MISMATCH,
    AlertKind::MARKET_DATA_STALE_WARNING, AlertKind::MARKET_DATA_STALE_ERROR,
    AlertKind::MARKET_DATA_INVALID,       AlertKind::MARKET_BOOK_CROSSED,
    AlertKind::MARKET_SEQUENCE_ANOMALY,   AlertKind::ORDER_STATE_UNKNOWN,
    AlertKind::JOURNAL_SEQUENCE_ANOMALY,  AlertKind::JOURNAL_RECORD_UNDECODABLE,
    AlertKind::JOURNAL_READ_FAILED,       AlertKind::EMERGENCY_RECORD,
};

constexpr std::string_view to_string(AlertKind v) noexcept
{
    switch (v) {
    case AlertKind::TRADING_STATE_CHANGED:
        return "TRADING_STATE_CHANGED";
    case AlertKind::TRADING_HALTED:
        return "TRADING_HALTED";
    case AlertKind::TRADING_DISABLED:
        return "TRADING_DISABLED";
    case AlertKind::TRADING_TRANSITION_INVALID:
        return "TRADING_TRANSITION_INVALID";
    case AlertKind::FUTURE_MODE_OBSERVED:
        return "FUTURE_MODE_OBSERVED";
    case AlertKind::RECONCILIATION_MISMATCH:
        return "RECONCILIATION_MISMATCH";
    case AlertKind::MARKET_DATA_STALE_WARNING:
        return "MARKET_DATA_STALE_WARNING";
    case AlertKind::MARKET_DATA_STALE_ERROR:
        return "MARKET_DATA_STALE_ERROR";
    case AlertKind::MARKET_DATA_INVALID:
        return "MARKET_DATA_INVALID";
    case AlertKind::MARKET_BOOK_CROSSED:
        return "MARKET_BOOK_CROSSED";
    case AlertKind::MARKET_SEQUENCE_ANOMALY:
        return "MARKET_SEQUENCE_ANOMALY";
    case AlertKind::ORDER_STATE_UNKNOWN:
        return "ORDER_STATE_UNKNOWN";
    case AlertKind::JOURNAL_SEQUENCE_ANOMALY:
        return "JOURNAL_SEQUENCE_ANOMALY";
    case AlertKind::JOURNAL_RECORD_UNDECODABLE:
        return "JOURNAL_RECORD_UNDECODABLE";
    case AlertKind::JOURNAL_READ_FAILED:
        return "JOURNAL_READ_FAILED";
    case AlertKind::EMERGENCY_RECORD:
        return "EMERGENCY_RECORD";
    }
    return "INVALID";
}

// The fixed severity of each kind; CRITICAL for an undefined value.
constexpr AlertSeverity severity_of(AlertKind v) noexcept
{
    switch (v) {
    case AlertKind::TRADING_STATE_CHANGED:
        return AlertSeverity::INFO;
    case AlertKind::MARKET_DATA_STALE_WARNING:
    case AlertKind::MARKET_BOOK_CROSSED:
    case AlertKind::MARKET_SEQUENCE_ANOMALY:
        return AlertSeverity::WARNING;
    case AlertKind::MARKET_DATA_STALE_ERROR:
    case AlertKind::MARKET_DATA_INVALID:
    case AlertKind::ORDER_STATE_UNKNOWN:
    case AlertKind::JOURNAL_RECORD_UNDECODABLE:
        return AlertSeverity::ERROR;
    case AlertKind::TRADING_HALTED:
    case AlertKind::TRADING_DISABLED:
    case AlertKind::TRADING_TRANSITION_INVALID:
    case AlertKind::FUTURE_MODE_OBSERVED:
    case AlertKind::RECONCILIATION_MISMATCH:
    case AlertKind::JOURNAL_SEQUENCE_ANOMALY:
    case AlertKind::JOURNAL_READ_FAILED:
    case AlertKind::EMERGENCY_RECORD:
        return AlertSeverity::CRITICAL;
    }
    return AlertSeverity::CRITICAL;
}

// One alert. `at` is the timestamp of the observed event (no clock is read).
// The optional fields are set when the kind has them; `value` is the kind's
// number: the age in nanoseconds (staleness), the sequence received
// (sequence anomalies), the discrepancy count (mismatch), the client order
// ID (order state unknown), the journal record number (journal kinds), the
// invalid reason (invalid transition), or the event type (emergency record);
// otherwise 0. Unsigned values above 2^63 - 1 are reported as 2^63 - 1.
struct Alert {
    AlertKind kind;
    AlertSeverity severity;
    domain::Timestamp at;
    std::optional<domain::GlobalTradingState> trading_state;
    std::optional<domain::FailClosedCause> cause;
    std::optional<domain::InstrumentId> instrument;
    std::int64_t value;

    friend bool operator==(const Alert&, const Alert&) = default;
};

// Receives alerts. Implementations must not throw and must not call back
// into the collector. An alert sink is an output of the observability plane
// only: it is not the journal and not the operator-control plane.
class AlertSink {
  public:
    virtual ~AlertSink() = default;

    virtual void on_alert(const Alert& alert) noexcept = 0;

  protected:
    AlertSink() = default;
    AlertSink(const AlertSink&) = default;
    AlertSink(AlertSink&&) = default;
    AlertSink& operator=(const AlertSink&) = default;
    AlertSink& operator=(AlertSink&&) = default;
};

// In-memory alert sink for tests: keeps every alert in order. If memory runs
// out the alert is counted in dropped() instead.
class RecordingAlertSink final : public AlertSink {
  public:
    RecordingAlertSink() = default;

    void on_alert(const Alert& alert) noexcept override;

    const std::vector<Alert>& alerts() const noexcept { return alerts_; }
    std::uint64_t dropped() const noexcept { return dropped_; }

  private:
    std::vector<Alert> alerts_;
    std::uint64_t dropped_ = 0;
};

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

// Staleness thresholds for MarketState ages. These are alerting thresholds
// only; the RMS limit (RMS_MARKET_STALE) is the risk config's and is not
// read here.
class ObservabilityConfig {
  public:
    // Both thresholds positive and warning <= error; nullopt otherwise.
    static constexpr std::optional<ObservabilityConfig>
    create(domain::Duration stale_warning_age, domain::Duration stale_error_age) noexcept
    {
        if (stale_warning_age.nanoseconds() <= 0 || stale_error_age < stale_warning_age) {
            return std::nullopt;
        }
        return ObservabilityConfig{stale_warning_age, stale_error_age};
    }

    constexpr domain::Duration stale_warning_age() const noexcept { return stale_warning_age_; }
    constexpr domain::Duration stale_error_age() const noexcept { return stale_error_age_; }

  private:
    constexpr ObservabilityConfig(domain::Duration warning, domain::Duration error) noexcept
        : stale_warning_age_{warning}, stale_error_age_{error}
    {
    }

    domain::Duration stale_warning_age_;
    domain::Duration stale_error_age_;
};

// ---------------------------------------------------------------------------
// Metrics
// ---------------------------------------------------------------------------

inline constexpr std::size_t rejection_code_count = domain::all_rejection_codes.size();
inline constexpr std::size_t order_event_type_count = 8;
inline constexpr std::size_t market_event_type_count = 3;
inline constexpr std::size_t reconciliation_status_count = 2;
inline constexpr std::size_t trading_state_count = domain::all_global_trading_states.size();
inline constexpr std::size_t fail_closed_cause_count = domain::all_fail_closed_causes.size();
inline constexpr std::size_t audit_event_type_count = 19;
inline constexpr std::size_t alert_severity_count = 4;

inline constexpr std::array<domain::OrderEventType, order_event_type_count> all_order_event_types{
    domain::OrderEventType::ACK,
    domain::OrderEventType::REJECT,
    domain::OrderEventType::PARTIAL_FILL,
    domain::OrderEventType::FULL_FILL,
    domain::OrderEventType::CANCEL_CONFIRMED,
    domain::OrderEventType::CANCEL_REJECTED,
    domain::OrderEventType::EXPIRY,
    domain::OrderEventType::SEND_UNKNOWN,
};

inline constexpr std::array<domain::MarketEventType, market_event_type_count>
    all_market_event_types{domain::MarketEventType::TRADE, domain::MarketEventType::BEST_BID,
                           domain::MarketEventType::BEST_ASK};

// Snapshot labels. Undefined values give "UNDEFINED".
constexpr std::string_view label_of(domain::OrderEventType v) noexcept
{
    switch (v) {
    case domain::OrderEventType::ACK:
        return "ACK";
    case domain::OrderEventType::REJECT:
        return "REJECT";
    case domain::OrderEventType::PARTIAL_FILL:
        return "PARTIAL_FILL";
    case domain::OrderEventType::FULL_FILL:
        return "FULL_FILL";
    case domain::OrderEventType::CANCEL_CONFIRMED:
        return "CANCEL_CONFIRMED";
    case domain::OrderEventType::CANCEL_REJECTED:
        return "CANCEL_REJECTED";
    case domain::OrderEventType::EXPIRY:
        return "EXPIRY";
    case domain::OrderEventType::SEND_UNKNOWN:
        return "SEND_UNKNOWN";
    }
    return "UNDEFINED";
}

constexpr std::string_view label_of(domain::MarketEventType v) noexcept
{
    switch (v) {
    case domain::MarketEventType::TRADE:
        return "TRADE";
    case domain::MarketEventType::BEST_BID:
        return "BEST_BID";
    case domain::MarketEventType::BEST_ASK:
        return "BEST_ASK";
    }
    return "UNDEFINED";
}

constexpr std::string_view label_of(domain::ReconciliationStatus v) noexcept
{
    switch (v) {
    case domain::ReconciliationStatus::MATCH:
        return "MATCH";
    case domain::ReconciliationStatus::MISMATCH:
        return "MISMATCH";
    }
    return "UNDEFINED";
}

constexpr std::string_view label_of(domain::AuditEventType v) noexcept
{
    using T = domain::AuditEventType;
    switch (v) {
    case T::MARKET_EVENT:
        return "MARKET_EVENT";
    case T::MARKET_STATE:
        return "MARKET_STATE";
    case T::STRATEGY_INTENT:
        return "STRATEGY_INTENT";
    case T::ORDER_INTENT:
        return "ORDER_INTENT";
    case T::RISK_DECISION:
        return "RISK_DECISION";
    case T::EXECUTION_REQUEST:
        return "EXECUTION_REQUEST";
    case T::ORDER_EVENT:
        return "ORDER_EVENT";
    case T::POSITION_SNAPSHOT:
        return "POSITION_SNAPSHOT";
    case T::RECONCILIATION_RESULT:
        return "RECONCILIATION_RESULT";
    case T::TRADING_STATE_TRANSITION:
        return "TRADING_STATE_TRANSITION";
    case T::ORDER_STATE_TRANSITION:
        return "ORDER_STATE_TRANSITION";
    case T::INVALID_TRANSITION:
        return "INVALID_TRANSITION";
    case T::CONFIG_LIFECYCLE:
        return "CONFIG_LIFECYCLE";
    case T::OPERATOR_ACTION:
        return "OPERATOR_ACTION";
    case T::ALERT:
        return "ALERT";
    case T::RISK_EVALUATION_INPUT:
        return "RISK_EVALUATION_INPUT";
    case T::BLOCKED_BY_KILL_SWITCH:
        return "BLOCKED_BY_KILL_SWITCH";
    case T::DUPLICATE_SUPPRESSED:
        return "DUPLICATE_SUPPRESSED";
    case T::CLOCK_REGRESSION:
        return "CLOCK_REGRESSION";
    }
    return "UNDEFINED";
}

// All counters, indexed by the numeric value of their enumeration.
struct Metrics {
    // RMS decisions. intent_evaluations == approvals + rejections.
    std::uint64_t intent_evaluations = 0;
    std::uint64_t approvals = 0;
    std::uint64_t rejections = 0;
    std::array<std::uint64_t, rejection_code_count> rejections_by_primary_code{};
    std::array<std::uint64_t, rejection_code_count> rejections_by_secondary_code{};

    // Order lifecycle.
    std::array<std::uint64_t, order_event_type_count> order_events_by_type{};
    std::uint64_t order_events_undefined = 0;

    // Market data.
    std::array<std::uint64_t, market_event_type_count> market_events_by_type{};
    std::uint64_t market_events_undefined = 0;
    std::uint64_t market_sequence_gaps = 0;
    std::uint64_t market_sequence_regressions = 0;
    std::uint64_t market_book_crossed = 0;
    std::uint64_t market_states = 0;
    std::uint64_t market_stale_warning = 0;
    std::uint64_t market_stale_error = 0;
    std::uint64_t market_states_invalid = 0;  // Invalid price or out of sequence.
    std::uint64_t market_states_crossed = 0;  // MarketValidity::not_crossed false.

    // Reconciliation.
    std::array<std::uint64_t, reconciliation_status_count> reconciliations_by_status{};
    std::uint64_t reconciliation_discrepancies = 0;

    // Trading state.
    std::uint64_t trading_transitions = 0;
    std::uint64_t trading_transitions_invalid = 0;
    std::uint64_t trading_states_undefined = 0;  // `to` is not a GlobalTradingState.
    std::array<std::uint64_t, trading_state_count> trading_entries_by_state{};
    std::array<std::uint64_t, fail_closed_cause_count> fail_closed_triggers_by_cause{};
    std::optional<domain::GlobalTradingState> current_trading_state;

    // Journal.
    std::uint64_t journal_records = 0;
    std::array<std::uint64_t, audit_event_type_count> journal_records_by_type{};
    std::uint64_t journal_records_undefined_type = 0;
    std::optional<std::uint64_t> journal_last_sequence;
    std::uint64_t journal_sequence_anomalies = 0;
    std::uint64_t journal_risk_decisions_undecodable = 0;
    std::uint64_t journal_read_failures = 0;
    std::uint64_t emergency_records = 0;

    // Alerts and health of the collector itself.
    std::array<std::uint64_t, alert_severity_count> alerts_by_severity{};
    std::uint64_t counter_saturations = 0;
    std::uint64_t internal_failures = 0;

    // Records of the types the kill switch journals: ALERT, OPERATOR_ACTION,
    // and TRADING_STATE_TRANSITION (saturating sum).
    std::uint64_t kill_switch_records() const noexcept;

    friend bool operator==(const Metrics&, const Metrics&) = default;
};

// ---------------------------------------------------------------------------
// Collector
// ---------------------------------------------------------------------------

class ObservabilityCollector {
  public:
    // `sink` may be null (alerts are then only counted). It must outlive the
    // collector.
    explicit ObservabilityCollector(ObservabilityConfig config, AlertSink* sink = nullptr) noexcept;

    ObservabilityCollector(const ObservabilityCollector&) = delete;
    ObservabilityCollector& operator=(const ObservabilityCollector&) = delete;
    ObservabilityCollector(ObservabilityCollector&&) = delete;
    ObservabilityCollector& operator=(ObservabilityCollector&&) = delete;
    ~ObservabilityCollector() = default;

    // Typed observations.
    void observe(const domain::RiskDecision& decision) noexcept;
    void observe(const domain::TradingTransition& transition) noexcept;
    void observe(const domain::OrderEvent& event) noexcept;
    void observe(const domain::MarketEvent& event) noexcept;
    void observe(const domain::MarketState& state) noexcept;
    void observe(const domain::ReconciliationResult& result) noexcept;
    // A record of `type` was written to the kill switch's secondary sink at
    // `at` (the journal could not take it).
    void observe_emergency_record(domain::AuditEventType type, domain::Timestamp at) noexcept;

    // Journal records. A record whose sequence is not the last one + 1 (1 for
    // the first) is a sequence anomaly; a record at or below the last
    // sequence is not counted again.
    void ingest(const audit::JournalRecord& record) noexcept;
    void ingest(std::span<const audit::JournalRecord> records) noexcept;
    // Reads the whole journal and ingests only the records after the last
    // sequence already ingested, so repeated calls tail the journal. Returns
    // the read failure, if any (counted and alerted at `at`, the caller's
    // injected-clock time; nothing is ingested).
    std::optional<audit::JournalFailure> ingest_all(const audit::JournalReader& reader,
                                                    domain::Timestamp at) noexcept;

    const Metrics& metrics() const noexcept { return metrics_; }

    // Text exposition of every counter in a fixed order (Prometheus-style
    // `name{label="value"} count` lines). nullopt if memory runs out.
    std::optional<std::string> snapshot() const noexcept;

  private:
    struct Book {
        std::optional<domain::Price> bid;
        std::optional<domain::Price> ask;
    };

    void bump(std::uint64_t& counter) noexcept;
    void add(std::uint64_t& counter, std::uint64_t amount) noexcept;
    void raise(AlertKind kind, domain::Timestamp at, std::int64_t value,
               std::optional<domain::GlobalTradingState> trading_state = std::nullopt,
               std::optional<domain::FailClosedCause> cause = std::nullopt,
               std::optional<domain::InstrumentId> instrument = std::nullopt) noexcept;
    void count_decision(domain::RiskDecisionType type, std::optional<domain::RejectionCode> primary,
                        std::span<const domain::RejectionCode> secondary) noexcept;

    ObservabilityConfig config_;
    AlertSink* sink_;
    Metrics metrics_;
    std::map<std::uint64_t, std::uint64_t> last_feed_sequence_;  // Producer -> sequence.
    std::map<std::uint64_t, Book> books_;                        // Instrument -> top of book.
};

}  // namespace trading_platform::observability
