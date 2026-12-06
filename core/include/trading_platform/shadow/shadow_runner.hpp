#pragma once

// SHADOW-mode orchestration on recorded data (TPLAT-042; system-context.md
// section 3, SHADOW: intents computed, RMS evaluated, never sent;
// component-boundaries.md sections 2-4; trading-state-machine.md sections
// 1-3; kill-switch-and-recovery.md section 1; rms-invariants.md INV-02, INV-13,
// INV-14).
//
// ShadowRunner wires one SHADOW session: market events enter through the
// market-data port, each fresh snapshot is offered to an injected
// IntentSource, every proposal becomes an OrderIntent evaluated by the real
// rms::RiskEngine, and every step is journaled through the injected
// JournalWriter and observed by an ObservabilityCollector.
//
// Zero sends, by construction:
//
//   - No constructor or member takes an execution::ExecutionPort, so no live,
//     simulated, or external venue adapter can be wired to the runner.
//   - The only port in the runner is its own ShadowExecutionPort, which the
//     kill switch needs for its cancel policy. It refuses every call
//     (VENUE_UNREACHABLE) and counts it: submits() and cancels() must stay 0.
//   - The runner never registers a working order with the kill switch, so
//     the kill switch has nothing to cancel.
//   - An APPROVED decision's ExecutionRequest is counted as withheld and
//     dropped inside the call; it is never passed anywhere.
//
// Lifecycle (trading-state-machine.md section 2):
//
//   start()             BOOT -> SELF_TEST -> DATA_WARMUP. The risk config is
//                       parsed, validated, and activated at the clock reading
//                       (CONFIG_LIFECYCLE VALIDATION and ACTIVATION records);
//                       the self-tests subscribe every instrument. Any
//                       failure is BOOT_FAILED or SELF_TEST_FAILED -> DISABLED.
//   on_market_event()   In DATA_WARMUP, WARMUP_COMPLETE (-> RECONCILING) once
//                       every instrument has a valid snapshot no older than
//                       stale_halt_age.
//   reconcile()         In RECONCILING: the internal view (no orders, flat
//                       positions: nothing is ever sent) against the external
//                       view; MATCH records RECONCILIATION_MATCH, anything
//                       else goes to HALTED.
//   human_enable()      HUMAN_ENABLE by an operator, requesting SHADOW only,
//                       after a recorded MATCH. The runner has no path to
//                       PAPER or to a future mode.
//
// Intents are proposed and evaluated in SHADOW and HALTED only (in HALTED RMS
// rejects them, RMS_TRADING_DISABLED first). Each evaluation is journaled as
// RISK_EVALUATION_INPUT immediately before RMS appends its RISK_DECISION, so
// the journal can be replayed by replay::ReplayEngine.
//
// Fail closed (section 3), always through the kill switch, which sets its
// latch and applies FAIL_CLOSED_TRIGGER:
//
//   MARKET_DATA_INVALID    a snapshot older than stale_halt_age in SHADOW, or
//                          a latching market-data error in any state
//   TIME_UNRELIABLE        the TimeReliabilityMonitor reports an anomaly
//   JOURNAL_WRITE_FAILURE  a record of the runner cannot be appended
//   RMS's cause            when an evaluation reports fail_closed
//   KILL_SWITCH            operator_kill()
//
// Journal records written by the runner: CONFIG_LIFECYCLE (config producer),
// MARKET_EVENT (format below), RISK_EVALUATION_INPUT, TRADING_STATE_TRANSITION
// (kill_switch::encode_trading_transition), and RECONCILIATION_RESULT
// (reconciliation::encode_reconciliation_result). RMS and the kill switch
// journal their own records.
//
// Time: the injected Clock only, read once per call by the runner (RMS, the
// kill switch, the reconciliation engine, and the market-data source read the
// same clock). No I/O, no randomness, no threads. Every member function is
// noexcept; allocation failure is counted, never thrown. Not thread-safe.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/execution/execution_port.hpp>
#include <trading_platform/kill_switch/kill_switch.hpp>
#include <trading_platform/market_data/market_data_port.hpp>
#include <trading_platform/observability/observability.hpp>
#include <trading_platform/reconciliation/reconciliation_engine.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/rms/risk_engine.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace trading_platform::shadow {

// ---------------------------------------------------------------------------
// MARKET_EVENT payload
// ---------------------------------------------------------------------------

// Payload of a MARKET_EVENT record written by the runner. audit_api has no
// encoder for this type; this one is owned by the runner until one exists.
// Integers little-endian, fixed width; exactly one encoding per record.
//
//   size  field
//   1     payload format version (market_event_format_version)
//   8     event contract ID (u64)
//   8     event producer ID (u64)
//   8     event sequence number (u64)
//   8     event produced at (i64)
//   8     instrument ID (u64)
//   1     event type (u8, MarketEventType)
//   8     price in 0.0001 units (i64)
//   8     size (i64)
//   8     exchange time (i64)
//   8     receive time (i64)
//   8     feed sequence (u64)
//   1     outcome (u8: 0 applied, otherwise 1 + the MarketDataError value)
inline constexpr std::uint8_t market_event_format_version = 1;
inline constexpr std::size_t market_event_payload_bytes = 83;

// The payload above, or nullopt if memory runs out.
[[nodiscard]] std::optional<std::vector<std::uint8_t>>
encode_market_event_record(const domain::MarketEvent& event,
                           std::optional<market_data::MarketDataError> outcome) noexcept;

// ---------------------------------------------------------------------------
// Intent source
// ---------------------------------------------------------------------------

// The terms of one proposed order for the instrument of the snapshot it was
// proposed from. The runner assigns the intent ID and contract header.
struct IntentProposal {
    domain::StrategyId strategy;
    domain::Side side;
    domain::Quantity quantity;
    domain::OrderType order_type;
    std::optional<domain::Price> limit_price;
    domain::TimeInForce time_in_force;

    friend bool operator==(const IntentProposal&, const IntentProposal&) = default;
};

// Proposes intents from market snapshots (the strategy side; a test supplies
// a deterministic one). Implementations must not throw and must not call
// back into the runner.
class IntentSource {
  public:
    virtual ~IntentSource() = default;

    // At most one proposal for state.instrument(), or nullopt.
    [[nodiscard]] virtual std::optional<IntentProposal>
    propose(const domain::MarketState& state) noexcept = 0;

  protected:
    IntentSource() = default;
    IntentSource(const IntentSource&) = default;
    IntentSource(IntentSource&&) = default;
    IntentSource& operator=(const IntentSource&) = default;
    IntentSource& operator=(IntentSource&&) = default;
};

// ---------------------------------------------------------------------------
// The port that never sends
// ---------------------------------------------------------------------------

// Execution port for SHADOW: there is no venue. Every call is refused with
// VENUE_UNREACHABLE and counted; advance_to() returns no events.
class ShadowExecutionPort final : public execution::ExecutionPort {
  public:
    ShadowExecutionPort() noexcept = default;

    [[nodiscard]] std::optional<execution::ExecutionError>
    submit(const domain::ExecutionRequest& request) noexcept override;
    [[nodiscard]] std::optional<execution::ExecutionError>
    request_cancel(domain::OrderId client_order_id) noexcept override;
    [[nodiscard]] execution::EventBatch advance_to(domain::Timestamp now) noexcept override;

    std::uint64_t submits() const noexcept { return submits_; }
    std::uint64_t cancels() const noexcept { return cancels_; }
    std::uint64_t advances() const noexcept { return advances_; }

  private:
    std::uint64_t submits_ = 0;
    std::uint64_t cancels_ = 0;
    std::uint64_t advances_ = 0;
};

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

// IDs for everything the runner and its components produce. All must be
// valid (non-zero), and the runner, config, kill-switch, and RMS producers
// distinct from each other.
struct ShadowIdentity {
    // MARKET_EVENT, RISK_EVALUATION_INPUT, TRADING_STATE_TRANSITION, and
    // RECONCILIATION_RESULT records; intents and position snapshots; the
    // internal reconciliation view.
    domain::ProducerId runner;
    domain::ProducerId config;       // CONFIG_LIFECYCLE records.
    domain::ProducerId kill_switch;  // Kill-switch records.
    // Contract ID and sequence of the runner's intents and position snapshots.
    domain::ContractId first_contract_id;
    domain::IntentId first_intent_id;
    rms::EngineIdentity rms;
    reconciliation::EngineIdentity reconciliation;
};

struct ShadowConfig {
    // Subscribed at start(); at least one, valid, and distinct.
    std::vector<domain::InstrumentId> instruments;
    // The risk config and its human approval record (risk-limit-schema.md).
    std::string risk_config_text;
    rms::ConfigApprovalRecord approval;
    // Margin view passed to RMS for every intent (INV-11). SHADOW has no
    // margin source (CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION); absent means
    // every intent is rejected with RMS_MARGIN.
    std::optional<rms::MarginView> margin;
    // A snapshot older than this in SHADOW is MARKET_DATA_INVALID; warm-up
    // needs every instrument valid and no older than this. Positive.
    domain::Duration stale_halt_age;
    // Largest allowed forward step between clock readings (INV-18). Positive.
    domain::Duration max_clock_forward_jump;
    reconciliation::ReconciliationPolicy reconciliation_policy;
    observability::ObservabilityConfig observability;
    ShadowIdentity identity;
};

// ---------------------------------------------------------------------------
// Results
// ---------------------------------------------------------------------------

// Why a call did not complete as asked. Numeric values may be reported;
// never change or reuse them.
enum class ShadowError : std::uint8_t {
    NOT_STARTED = 0,          // start() has not been called.
    ALREADY_STARTED = 1,      // start() called twice.
    INVALID_CONFIG = 2,       // Identity, instruments, or durations invalid (DISABLED).
    CONFIG_REJECTED = 3,      // The risk config failed to load or activate (DISABLED).
    SELF_TEST_FAILED = 4,     // A self-test failed (DISABLED).
    WRONG_STATE = 5,          // Not allowed in the current trading state; nothing applied.
    INVALID_OPERATOR = 6,     // OperatorId zero; nothing applied.
    MARKET_DATA_REFUSED = 7,  // The port refused the event (recorded and counted).
    FAIL_CLOSED = 8,          // The call ended in HALTED or DISABLED.
    JOURNAL_FAILED = 9,       // A record could not be appended (fail closed).
    RESOURCE_EXHAUSTED = 10,  // Memory ran out (fail closed).
    IDENTITY_EXHAUSTED = 11,  // A contract or intent ID counter ran out (fail closed).
};

inline constexpr std::uint8_t shadow_error_count = 12;

constexpr std::string_view to_string(ShadowError v) noexcept
{
    switch (v) {
    case ShadowError::NOT_STARTED:
        return "NOT_STARTED";
    case ShadowError::ALREADY_STARTED:
        return "ALREADY_STARTED";
    case ShadowError::INVALID_CONFIG:
        return "INVALID_CONFIG";
    case ShadowError::CONFIG_REJECTED:
        return "CONFIG_REJECTED";
    case ShadowError::SELF_TEST_FAILED:
        return "SELF_TEST_FAILED";
    case ShadowError::WRONG_STATE:
        return "WRONG_STATE";
    case ShadowError::INVALID_OPERATOR:
        return "INVALID_OPERATOR";
    case ShadowError::MARKET_DATA_REFUSED:
        return "MARKET_DATA_REFUSED";
    case ShadowError::FAIL_CLOSED:
        return "FAIL_CLOSED";
    case ShadowError::JOURNAL_FAILED:
        return "JOURNAL_FAILED";
    case ShadowError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    case ShadowError::IDENTITY_EXHAUSTED:
        return "IDENTITY_EXHAUSTED";
    }
    return "INVALID";
}

// One RMS evaluation, as reported.
struct ShadowDecision {
    domain::IntentId intent;
    domain::InstrumentId instrument;
    domain::Side side;
    domain::Quantity quantity;
    domain::OrderType order_type;
    std::optional<domain::Price> limit_price;
    domain::GlobalTradingState trading_state;  // Passed to RMS.
    rms::EvaluationStatus status;
    std::optional<domain::RejectionCode> primary_code;
    std::vector<domain::RejectionCode> secondary_codes;
    domain::Timestamp evaluated_at;
    // APPROVED only: the client order ID of the request RMS issued, which was
    // withheld (never sent).
    std::optional<domain::OrderId> withheld_client_order_id;

    friend bool operator==(const ShadowDecision&, const ShadowDecision&) = default;
};

inline constexpr std::size_t rejection_code_count = domain::all_rejection_codes.size();

struct ShadowSummary {
    std::uint64_t market_events = 0;          // Offered to on_market_event().
    std::uint64_t market_events_applied = 0;  // Accepted by the port.
    std::uint64_t market_events_refused = 0;
    std::uint64_t market_states = 0;  // Snapshots taken.
    std::uint64_t intents_proposed = 0;
    std::uint64_t proposals_invalid = 0;  // Terms the contracts refuse; not evaluated.
    std::uint64_t evaluations = 0;        // RMS calls.
    std::uint64_t approvals = 0;
    std::uint64_t rejections = 0;
    std::uint64_t evaluation_failures = 0;  // AUDIT_UNAVAILABLE or INTERNAL_FAILURE.
    std::uint64_t requests_withheld = 0;    // Issued by RMS and never sent.
    std::array<std::uint64_t, rejection_code_count> rejections_by_primary_code{};
    std::uint64_t fail_closed_activations = 0;  // Kill-switch activations by the runner.
    std::uint64_t operator_kills = 0;
    std::uint64_t records_written = 0;  // Records the runner itself appended.
    std::uint64_t journal_failures = 0;
    std::uint64_t internal_failures = 0;  // Memory exhaustion (fail closed).

    friend bool operator==(const ShadowSummary&, const ShadowSummary&) = default;
};

// ---------------------------------------------------------------------------
// ShadowRunner
// ---------------------------------------------------------------------------

class ShadowRunner {
  public:
    // Keeps references to everything passed by reference, which must outlive
    // the runner; `alerts` may be null. The trading state machine starts in
    // BOOT at one clock reading. Nothing else happens until start().
    ShadowRunner(ShadowConfig config, audit::JournalWriter& journal, const domain::Clock& clock,
                 market_data::MarketDataPort& market, IntentSource& intents,
                 kill_switch::SecondarySink& secondary, observability::AlertSink* alerts) noexcept;

    ShadowRunner(const ShadowRunner&) = delete;
    ShadowRunner& operator=(const ShadowRunner&) = delete;
    ShadowRunner(ShadowRunner&&) = delete;
    ShadowRunner& operator=(ShadowRunner&&) = delete;
    ~ShadowRunner() = default;

    // BOOT -> SELF_TEST -> DATA_WARMUP (see the header comment).
    [[nodiscard]] std::optional<ShadowError> start() noexcept;

    // Applies, journals, and observes one market event; then warm-up, the
    // staleness check, and (SHADOW, HALTED) one intent evaluation.
    [[nodiscard]] std::optional<ShadowError>
    on_market_event(const domain::MarketEvent& event) noexcept;

    // Snapshots every instrument at the clock reading (observed); in SHADOW a
    // snapshot older than stale_halt_age fails closed (MARKET_DATA_INVALID).
    [[nodiscard]] std::optional<ShadowError> heartbeat() noexcept;

    // RECONCILING only. `external` is nullopt when the venue view could not
    // be obtained (RECONCILIATION_UNAVAILABLE -> HALTED).
    [[nodiscard]] std::optional<ShadowError>
    reconcile(const std::optional<reconciliation::StateView>& external) noexcept;

    // HUMAN_ENABLE requesting SHADOW; RECONCILING after a MATCH only.
    [[nodiscard]] std::optional<ShadowError> human_enable(domain::OperatorId operator_id) noexcept;

    // An operator's kill command (kill_switch::activate_by_operator).
    [[nodiscard]] std::optional<ShadowError> operator_kill(domain::OperatorId operator_id,
                                                           std::string_view reason) noexcept;

    domain::GlobalTradingState trading_state() const noexcept { return trading_.state(); }
    const domain::TradingStateMachine& trading_state_machine() const noexcept { return trading_; }
    bool kill_switch_active() const noexcept;
    bool started() const noexcept { return started_; }

    // Calls to the runner's execution port: both must stay 0.
    std::uint64_t submits() const noexcept { return port_.submits(); }
    std::uint64_t cancels() const noexcept { return port_.cancels(); }

    const ShadowSummary& summary() const noexcept { return summary_; }
    const std::vector<ShadowDecision>& decisions() const noexcept { return decisions_; }
    const observability::ObservabilityCollector& observability() const noexcept
    {
        return collector_;
    }
    // The config that was activated, once start() has loaded it.
    const std::optional<rms::LoadedRiskConfig>& active_config() const noexcept { return loaded_; }

    // The decision report: a summary, one line per decision, and the
    // observability snapshot, in a fixed order. nullopt if memory runs out.
    [[nodiscard]] std::optional<std::string> report() const noexcept;

  private:
    // Forwards kill-switch emergency records to the caller's sink and counts
    // them in the collector.
    class EmergencyForwarder final : public kill_switch::SecondarySink {
      public:
        EmergencyForwarder(kill_switch::SecondarySink& next,
                           observability::ObservabilityCollector& collector) noexcept
            : next_{&next}, collector_{&collector}
        {
        }

        void record_emergency(const kill_switch::EmergencyRecord& record) noexcept override;

      private:
        kill_switch::SecondarySink* next_;
        observability::ObservabilityCollector* collector_;
    };

    bool validate_config() const noexcept;
    std::optional<ShadowError> load_config(domain::Timestamp now) noexcept;
    std::optional<ShadowError> fail_start(domain::TradingEvent event, ShadowError error,
                                          domain::Timestamp now) noexcept;
    std::optional<ShadowError> check_time(domain::Timestamp now) noexcept;
    std::optional<ShadowError> warm_up(const domain::MarketState& state,
                                       domain::Timestamp now) noexcept;
    std::optional<ShadowError> evaluate(const domain::MarketState& state,
                                        domain::Timestamp now) noexcept;
    // A port error: MARKET_DATA_INVALID if it latches, otherwise refused.
    std::optional<ShadowError> market_failure(market_data::MarketDataError error,
                                              domain::Timestamp now) noexcept;

    // Applies a non-trigger input, journals and observes the transition.
    void apply(const domain::TradingInput& input) noexcept;
    // Every fail-closed condition: the kill switch's activation (or, before
    // it exists, the trigger applied directly).
    void fail_closed(domain::FailClosedCause cause, domain::Timestamp now) noexcept;
    bool append(const audit::JournalResult<audit::JournalEntry>& entry) noexcept;
    bool journal_transition(const domain::TradingTransition& transition) noexcept;
    std::optional<domain::ContractHeader> next_header(domain::Timestamp now) noexcept;
    bool halted_or_disabled() const noexcept;

    ShadowConfig config_;
    audit::JournalWriter& journal_;
    const domain::Clock& clock_;
    market_data::MarketDataPort& market_;
    IntentSource& intents_;

    ShadowExecutionPort port_;
    domain::TradingStateMachine trading_;
    observability::ObservabilityCollector collector_;
    EmergencyForwarder secondary_;

    std::optional<domain::TimeReliabilityMonitor> time_;
    std::optional<kill_switch::KillSwitchController> kill_switch_;
    std::optional<reconciliation::ReconciliationEngine> reconciliation_;
    std::optional<rms::LoadedRiskConfig> loaded_;
    std::optional<rms::RiskEngine> rms_;

    bool started_ = false;
    std::optional<std::uint64_t> next_contract_;
    std::optional<std::uint64_t> next_intent_;
    std::map<std::uint64_t, bool> warm_;  // Instrument -> fresh valid snapshot seen.

    ShadowSummary summary_;
    std::vector<ShadowDecision> decisions_;
};

}  // namespace trading_platform::shadow
