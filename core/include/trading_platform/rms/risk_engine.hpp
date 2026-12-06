#pragma once

// Pre-trade risk engine (TPLAT-020; rms-invariants.md; rejection-taxonomy.md;
// component-boundaries.md sections 2-4).
//
// RiskEngine evaluates one OrderIntent against the RiskInputs view, the global
// trading state, its RiskConfig, and one reading of the injected Clock. Every
// check of rms-invariants.md section 3 is evaluated; every failing code is
// recorded in check_order (below), and the first one is the primary code.
//
// Journal before release (INV-14, rule R2): every decision, APPROVED or
// REJECTED, is appended to the injected JournalWriter before evaluate_order()
// returns. An ExecutionRequest is issued, through ExecutionRequestIssuer, only
// after the APPROVED decision has been confirmed durable. If the append fails
// (or the journal has already halted), nothing is issued: the result is
// AUDIT_UNAVAILABLE with a REJECTED decision that includes RMS_AUDIT_UNAVAILABLE,
// and fail_closed is JOURNAL_WRITE_FAILURE, which the caller must apply to the
// TradingStateMachine (trading-state-machine.md section 3).
//
// Fail closed (INV-03): a missing, inconsistent, or out-of-range input fails
// the check it feeds, with that check's code. An invalid config fails every
// decision with RMS_CONFIG_INVALID and skips the checks that need limits.
// evaluate_order() never throws; if no decision can be formed at all (ID
// exhaustion, memory exhaustion), the result is INTERNAL_FAILURE with no
// request.
//
// Deterministic (INV-02): the decision depends only on the inputs, the
// engine's own state (seen intent IDs, the approvals in the rate window, the
// ID counters, the last clock reading), the config, and the clock reading.
// No I/O, no ambient time, no randomness. Not thread-safe.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/rms/issuer.hpp>
#include <trading_platform/rms/risk_config.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <set>
#include <span>
#include <string_view>

namespace trading_platform::rms {

// ---------------------------------------------------------------------------
// Check order (rms-invariants.md section 3)
// ---------------------------------------------------------------------------

// Every rejection code in evaluation order. Recorded codes follow this order,
// so the primary code is the first failure.
inline constexpr std::array<domain::RejectionCode, 22> check_order{
    // 1. Trading state / kill switch / audit / time / config / reconciliation
    domain::RejectionCode::RMS_TRADING_DISABLED,
    domain::RejectionCode::RMS_KILL_SWITCH,
    domain::RejectionCode::RMS_AUDIT_UNAVAILABLE,
    domain::RejectionCode::RMS_TIME_UNRELIABLE,
    domain::RejectionCode::RMS_CONFIG_INVALID,
    domain::RejectionCode::RMS_RECONCILIATION_REQUIRED,
    // 2. Execution health
    domain::RejectionCode::RMS_EXECUTION_DEGRADED,
    // 3. Allow-lists and duplicates
    domain::RejectionCode::RMS_INSTRUMENT_DENIED,
    domain::RejectionCode::RMS_DUPLICATE_INTENT,
    domain::RejectionCode::RMS_DUPLICATE_ORDER,
    // 4. Market freshness and validity, price bounds
    domain::RejectionCode::RMS_MARKET_STALE,
    domain::RejectionCode::RMS_MARKET_INVALID,
    domain::RejectionCode::RMS_PRICE_BAND,
    // 5. Order size, notional, open orders, rate
    domain::RejectionCode::RMS_ORDER_SIZE,
    domain::RejectionCode::RMS_NOTIONAL_LIMIT,
    domain::RejectionCode::RMS_OPEN_ORDER_LIMIT,
    domain::RejectionCode::RMS_ORDER_RATE,
    // 6. Position, exposure, loss, drawdown, margin
    domain::RejectionCode::RMS_POSITION_LIMIT,
    domain::RejectionCode::RMS_EXPOSURE_LIMIT,
    domain::RejectionCode::RMS_DAILY_LOSS,
    domain::RejectionCode::RMS_DRAWDOWN,
    domain::RejectionCode::RMS_MARGIN,
};

// Stage (1-6) of rms-invariants.md section 3 for a code; 0 for an undefined
// value.
constexpr int check_stage(domain::RejectionCode code) noexcept
{
    using C = domain::RejectionCode;
    switch (code) {
    case C::RMS_TRADING_DISABLED:
    case C::RMS_KILL_SWITCH:
    case C::RMS_AUDIT_UNAVAILABLE:
    case C::RMS_TIME_UNRELIABLE:
    case C::RMS_CONFIG_INVALID:
    case C::RMS_RECONCILIATION_REQUIRED:
        return 1;
    case C::RMS_EXECUTION_DEGRADED:
        return 2;
    case C::RMS_INSTRUMENT_DENIED:
    case C::RMS_DUPLICATE_INTENT:
    case C::RMS_DUPLICATE_ORDER:
        return 3;
    case C::RMS_MARKET_STALE:
    case C::RMS_MARKET_INVALID:
    case C::RMS_PRICE_BAND:
        return 4;
    case C::RMS_ORDER_SIZE:
    case C::RMS_NOTIONAL_LIMIT:
    case C::RMS_OPEN_ORDER_LIMIT:
    case C::RMS_ORDER_RATE:
        return 5;
    case C::RMS_POSITION_LIMIT:
    case C::RMS_EXPOSURE_LIMIT:
    case C::RMS_DAILY_LOSS:
    case C::RMS_DRAWDOWN:
    case C::RMS_MARGIN:
        return 6;
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Inputs
// ---------------------------------------------------------------------------

// Health of the execution adapter, as reported by orchestration (INV-17).
enum class ExecutionHealth : std::uint8_t {
    HEALTHY = 0,
    DEGRADED = 1,
    DISCONNECTED = 2,
};

constexpr std::string_view to_string(ExecutionHealth v) noexcept
{
    switch (v) {
    case ExecutionHealth::HEALTHY:
        return "HEALTHY";
    case ExecutionHealth::DEGRADED:
        return "DEGRADED";
    case ExecutionHealth::DISCONNECTED:
        return "DISCONNECTED";
    }
    return "INVALID";
}

// Margin for this order from the margin source (INV-11). Source and semantics
// are CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION; RMS only compares the values.
struct MarginView {
    domain::Money available;
    domain::Money required;  // Margin the order would need.
};

// Read-only view of everything RMS needs for one intent (component-boundaries
// section 2, rule 3). The referenced objects must outlive the call. Money
// amounts use the same 0.0001 units as Price.
struct RiskInputs {
    const domain::OrderIntent& intent;
    // Snapshot for the intent's instrument (INV-06, INV-07).
    const domain::MarketState& market;
    // Position in the intent's instrument, including partial fills (INV-09).
    const domain::PositionSnapshot& position;
    // Unfilled quantity of open orders in the intent's instrument, including
    // orders with a pending cancel (INV-09). Must not be negative.
    domain::Quantity working_buy_quantity;
    domain::Quantity working_sell_quantity;
    // Open orders across all instruments (INV-08).
    std::uint32_t open_order_count;
    // Orders in SUBMITTED_UNKNOWN or RECONCILIATION_REQUIRED (INV-15).
    std::uint32_t unresolved_order_count;
    // Client order IDs of live orders (RMS_DUPLICATE_ORDER).
    std::span<const domain::OrderId> live_client_order_ids;
    // Aggregate exposure across instruments, including working orders
    // (INV-09). Gross must not be negative; net is signed (long positive).
    domain::Money gross_exposure;
    domain::Money net_exposure;
    // Loss today and drawdown from peak, as non-negative magnitudes (INV-10).
    domain::Money daily_loss;
    domain::Money drawdown;
    // Absent when the margin source is unknown or unavailable (INV-11).
    std::optional<MarginView> margin;
    bool kill_switch_active;  // INV-13
    // The kill-switch latch epoch current with kill_switch_active
    // (KillSwitchController::epoch(); ADR-0003 D9(c), TPLAT-052). Copied into
    // the issued ExecutionRequest. A zero (invalid) epoch is rejected with
    // RMS_KILL_SWITCH: without a known epoch the kill switch state is unknown.
    domain::KillSwitchEpoch kill_switch_epoch;
    ExecutionHealth execution_health;
    domain::TimeHealth time_health;  // From the TimeReliabilityMonitor (INV-18).
};

// Numbering of the first IDs this engine assigns. Each counter only moves
// forward; orchestration must start them above every value used before (for
// example, from the journal after a restart). All must be valid (non-zero).
struct EngineIdentity {
    domain::ProducerId producer;
    domain::ContractId first_contract_id;
    domain::SequenceNumber first_sequence;
    domain::RiskDecisionId first_decision_id;
    domain::OrderId first_client_order_id;
};

// ---------------------------------------------------------------------------
// Result
// ---------------------------------------------------------------------------

// Numeric values may be journaled or reported; never reuse them.
enum class EvaluationStatus : std::uint8_t {
    APPROVED = 0,           // Decision journaled; request issued.
    REJECTED = 1,           // Decision journaled; no request.
    AUDIT_UNAVAILABLE = 2,  // Decision could not be journaled; no request.
    INTERNAL_FAILURE = 3,   // No decision could be completed; no request.
};

constexpr std::string_view to_string(EvaluationStatus v) noexcept
{
    switch (v) {
    case EvaluationStatus::APPROVED:
        return "APPROVED";
    case EvaluationStatus::REJECTED:
        return "REJECTED";
    case EvaluationStatus::AUDIT_UNAVAILABLE:
        return "AUDIT_UNAVAILABLE";
    case EvaluationStatus::INTERNAL_FAILURE:
        return "INTERNAL_FAILURE";
    }
    return "INVALID";
}

// Why a config was refused (every decision is then RMS_CONFIG_INVALID).
enum class ConfigError : std::uint8_t {
    MISSING_FIELD = 0,         // A policy value is not set.
    OUT_OF_RANGE = 1,          // A value fails a structural bound.
    CHECKSUM_MISMATCH = 2,     // checksum differs from the content's checksum.
    NOT_APPROVED = 3,          // Version or checksum differs from the approved record.
    CHECKSUM_UNAVAILABLE = 4,  // The checksum could not be computed.
};

constexpr std::string_view to_string(ConfigError v) noexcept
{
    switch (v) {
    case ConfigError::MISSING_FIELD:
        return "MISSING_FIELD";
    case ConfigError::OUT_OF_RANGE:
        return "OUT_OF_RANGE";
    case ConfigError::CHECKSUM_MISMATCH:
        return "CHECKSUM_MISMATCH";
    case ConfigError::NOT_APPROVED:
        return "NOT_APPROVED";
    case ConfigError::CHECKSUM_UNAVAILABLE:
        return "CHECKSUM_UNAVAILABLE";
    }
    return "INVALID";
}

// The check RiskEngine applies to its config when it is constructed: every
// field present, structural bounds, checksum, and approval (version and
// checksum equal to `approved`). nullopt if the config is accepted. Pure.
[[nodiscard]] std::optional<ConfigError>
validate_risk_config(const RiskConfig& config, const domain::ConfigRecord& approved) noexcept;

struct RiskEvaluationResult {
    EvaluationStatus status;
    // Present unless status is INTERNAL_FAILURE before a decision was formed.
    std::optional<domain::RiskDecision> decision;
    // Present only when status is APPROVED.
    std::optional<domain::ExecutionRequest> request;
    // True when `decision` was confirmed durable by the journal.
    bool journaled;
    // A trading-state trigger the caller must apply (trading-state-machine.md
    // section 3). JOURNAL_WRITE_FAILURE on every journal failure; otherwise a
    // global code's cause, only while the state is PAPER or SHADOW. A
    // disabling cause (CONFIG_MISMATCH) takes precedence.
    std::optional<domain::FailClosedCause> fail_closed;
    // The journal's failure when status is AUDIT_UNAVAILABLE.
    std::optional<audit::JournalFailure> journal_failure;
};

// ---------------------------------------------------------------------------
// RiskEngine
// ---------------------------------------------------------------------------

class RiskEngine {
  public:
    // The config is checked here, once; the result is config_error(). The
    // engine keeps references to `journal` and `clock`, which must outlive it.
    RiskEngine(audit::JournalWriter& journal, const domain::Clock& clock, RiskConfig config,
               domain::ConfigRecord approved, EngineIdentity identity) noexcept;

    RiskEngine(const RiskEngine&) = delete;
    RiskEngine& operator=(const RiskEngine&) = delete;
    RiskEngine(RiskEngine&&) = delete;
    RiskEngine& operator=(RiskEngine&&) = delete;
    ~RiskEngine() = default;

    // Evaluates one intent; see the header comment. Reads the clock once.
    [[nodiscard]] RiskEvaluationResult
    evaluate_order(const RiskInputs& inputs, domain::ReachableTradingState trading_state) noexcept;

    // Why the config was refused, or nullopt if it is valid and approved.
    std::optional<ConfigError> config_error() const noexcept { return config_error_; }
    const RiskConfig& config() const noexcept { return config_; }
    const domain::ConfigRecord& approved_config() const noexcept { return approved_; }

  private:
    // Next value of a forward-only ID counter; empty once exhausted.
    class Counter {
      public:
        explicit Counter(std::uint64_t first) noexcept;
        // True if at least n more values can be taken.
        bool has(std::uint64_t n) const noexcept;
        std::optional<std::uint64_t> peek() const noexcept { return next_; }
        std::optional<std::uint64_t> take() noexcept;

      private:
        std::optional<std::uint64_t> next_;
    };

    struct Checks;

    RiskEvaluationResult evaluate(const RiskInputs& inputs, domain::ReachableTradingState state);
    Checks run_checks(const RiskInputs& inputs, domain::ReachableTradingState state,
                      domain::Timestamp now);
    std::optional<domain::ContractHeader> next_header(domain::Timestamp now);

    audit::JournalWriter& journal_;
    const domain::Clock& clock_;
    const RiskConfig config_;
    const domain::ConfigRecord approved_;
    const std::optional<ConfigError> config_error_;
    const domain::ProducerId producer_;
    Counter contract_ids_;
    Counter sequences_;
    Counter decision_ids_;
    Counter order_ids_;
    std::optional<domain::Timestamp> last_reading_;
    std::set<std::uint64_t> seen_intents_;
    std::deque<domain::Timestamp> approvals_;  // Approval times in the rate window.
};

}  // namespace trading_platform::rms
