#pragma once

// Offline composition root (TPLAT-064; ADR-0004 E2, E2-A1 and the TPLAT-064
// Gate 0 rulings C1-C7; trading-state-machine.md sections 1-3;
// operator-procedures.md sections 2, 5, and 6; kill-switch-and-recovery.md).
//
// PlatformRunner assembles one offline platform session from the production
// components:
//
//   - the injected Clock and audit journal (JournalWriter);
//   - the risk config loader and rms::RiskEngine;
//   - kill_switch::KillSwitchController, the only send path (TPLAT-052);
//   - in PAPER, orchestration::OrchestrationEngine with the synthetic
//     Symphony XTS v2 sandbox (sandbox::SyntheticXtsV2) as its execution
//     port and order query port; in SHADOW, a refusing execution port that
//     sends nothing and an RMS-approved request that is withheld;
//   - the injected market-data port (adapter_recorded_market_data or
//     adapter_dhan_market_data; the composition root feeds or pumps it);
//   - reconciliation::ReconciliationEngine and
//     observability::ObservabilityCollector;
//   - the two XTS translation layers (adapter_xts_rest, adapter_xts_socketio),
//     created at SELF_TEST against the injected transports and checked with
//     one offline round trip each (Gate 0 C4). They are not connected to any
//     send path: no XTS execution adapter exists.
//
// The trading mode is the risk config's: PAPER or SHADOW. Any other mode is
// refused at boot. No reachable state is LIMITED_LIVE or LIVE
// (domain::ReachableTradingState), and a request for either is applied to the
// trading state machine, which refuses it and fails closed (TPLAT-044: live
// trading is NO-GO).
//
// Lifecycle (trading-state-machine.md section 2):
//
//   start()            BOOT -> SELF_TEST -> DATA_WARMUP. The risk config is
//                      loaded and activated (CONFIG_LIFECYCLE records), the
//                      venue, kill switch, and engines are created, and the
//                      self-tests run (journal, latch, subscriptions, venue,
//                      both translation round trips). Any failure is
//                      BOOT_FAILED or SELF_TEST_FAILED -> DISABLED.
//   heartbeat()        Snapshots every instrument. In DATA_WARMUP,
//                      WARMUP_COMPLETE (-> RECONCILING) once each has a
//                      valid snapshot no older than stale_halt_age. In PAPER
//                      and SHADOW a stale or invalid snapshot fails closed
//                      (MARKET_DATA_INVALID). In PAPER it then polls the
//                      orchestration engine (events, timeouts, queries).
//   reconcile()        RECONCILING only: the internal view (the orders and
//                      fills the engine holds; nothing in SHADOW) against the
//                      venue's view (the sandbox in PAPER; in SHADOW the
//                      refusing port's, which holds nothing). MATCH records
//                      RECONCILIATION_MATCH; anything else goes to HALTED.
//   evaluate_intent()  One intent through RMS (journaled first, INV-02). In
//                      PAPER an approved request goes to the orchestration
//                      engine; in SHADOW it is withheld.
//
// Operator actions (halt, latch reset, recovery, enable, hard stop) are
// private: only kill_switch::OperatorConsole, the operator-control plane, can
// call them, and only it can create the OperatorAuthority the latch reset
// needs (operator-procedures.md section 6; Gate 0 C2, C5).
//
// Fail closed (section 3). The runner's own conditions go through the kill
// switch, which sets its latch and applies FAIL_CLOSED_TRIGGER: stale or
// invalid market data, a latching market-data error, time unreliable, a
// journal failure, RMS's cause, and an allocation failure (KILL_SWITCH). The
// orchestration engine raises its own causes (ORDER_STATE_UNKNOWN,
// INVALID_ORDER_TRANSITION, EXECUTION_DISCONNECT, and its journal, clock,
// and allocation failures) through the same kill switch (TPLAT-068 ruling,
// option (a)), so every halt sets the latch and needs the same two-step
// recovery. After a kill-switch activation the runner raised in PAPER, the
// cancel summary is passed to the engine; the engine applies the summary of
// its own activations, and the runner observes their reports after every
// engine call.
//
// Time: the injected Clock only, read once per call by the runner. No I/O,
// no ambient time, no randomness, no threads, no assert. Every member function
// is noexcept; allocation failure is counted and fails closed, never thrown.
// Not thread-safe; not copyable or movable (components keep references into
// it).

#include <trading_platform/adapters/http_transport_port.hpp>
#include <trading_platform/adapters/socketio_transport_port.hpp>
#include <trading_platform/adapters/xts_rest_translator.hpp>
#include <trading_platform/adapters/xts_socketio_translator.hpp>
#include <trading_platform/audit/journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/kill_switch/kill_switch.hpp>
#include <trading_platform/market_data/market_data_port.hpp>
#include <trading_platform/observability/observability.hpp>
#include <trading_platform/orchestration/orchestration.hpp>
#include <trading_platform/reconciliation/reconciliation_engine.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/rms/risk_engine.hpp>
#include <trading_platform/sandbox/synthetic_xts_v2.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace trading_platform::runner {

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

// IDs for everything the runner and its components produce. All must be
// valid (non-zero); the runner, config, kill-switch, RMS, reconciliation,
// and venue producers distinct from each other.
struct RunnerIdentity {
    // TRADING_STATE_TRANSITION, RISK_EVALUATION_INPUT, and
    // RECONCILIATION_RESULT records; intents, position snapshots, and the
    // internal reconciliation view.
    domain::ProducerId runner;
    domain::ProducerId config;       // CONFIG_LIFECYCLE records.
    domain::ProducerId kill_switch;  // Kill-switch records.
    // Orchestration records (PAPER); may equal `runner` (TPLAT-053 journals
    // under one producer).
    domain::ProducerId orchestration;
    domain::ContractId first_contract_id;  // Intents and position snapshots.
    domain::IntentId first_intent_id;
    // The first latch epoch, above every epoch used before (from the journal
    // after a restart; TPLAT-052).
    domain::KillSwitchEpoch first_kill_switch_epoch;
    rms::EngineIdentity rms;
    reconciliation::EngineIdentity reconciliation;
    // The PAPER venue's events, and the source of the venue's view.
    adapters::SimulatedMatcherIdentity venue;
};

// The offline translation round trips of SELF_TEST (Gate 0 C4). Every value
// is synthetic and injected: no host, path, or credential of a real venue is
// written in this repository (ADR-0004 E3, E5).
struct TranslationProbe {
    adapters::XtsRestConfig rest;
    adapters::XtsAppKey app_key;
    adapters::XtsSecretKey secret_key;
    adapters::XtsSocketIoConfig stream;
    adapters::XtsSocketIoSessionToken stream_token;
    // Most frames read from the stream transport; positive.
    std::uint32_t max_stream_frames;
};

struct RunnerConfig {
    // Subscribed at start(); at least one, valid, and distinct.
    std::vector<domain::InstrumentId> instruments;
    // The risk config and its human approval record (risk-limit-schema.md).
    // Its mode (PAPER or SHADOW) is the runner's mode.
    std::string risk_config_text;
    rms::ConfigApprovalRecord approval;
    // Margin view passed to RMS (INV-11). There is no margin source offline
    // (Q18); absent means every intent is rejected with RMS_MARGIN.
    std::optional<rms::MarginView> margin;
    // A snapshot older than this in PAPER or SHADOW fails closed; warm-up
    // needs every instrument valid and no older than this. Positive.
    domain::Duration stale_halt_age;
    // Largest allowed forward step between clock readings (INV-18). Positive.
    domain::Duration max_clock_forward_jump;
    reconciliation::ReconciliationPolicy reconciliation_policy;
    observability::ObservabilityConfig observability;
    // PAPER only (unused in SHADOW): the engine's windows and their approval
    // record, and the synthetic venue's behaviour (every value unconfirmed).
    orchestration::OrchestrationConfig orchestration;
    domain::ConfigRecord orchestration_approval;
    sandbox::XtsFixture venue_fixture;
    TranslationProbe probe;
    RunnerIdentity identity;
};

// ---------------------------------------------------------------------------
// Results
// ---------------------------------------------------------------------------

// Why a call did not complete as asked. Numeric values may be reported;
// never change or reuse them.
enum class RunnerError : std::uint8_t {
    NOT_STARTED = 0,           // start() has not been called.
    ALREADY_STARTED = 1,       // start() called twice.
    INVALID_CONFIG = 2,        // Identity, instruments, or durations invalid (DISABLED).
    CONFIG_REJECTED = 3,       // A config failed to load, activate, or match (DISABLED).
    SELF_TEST_FAILED = 4,      // A self-test failed (DISABLED).
    WRONG_STATE = 5,           // Not allowed in the current state; nothing applied.
    INVALID_OPERATOR = 6,      // OperatorId zero; nothing applied.
    INVALID_REASON = 7,        // Reason empty or too long; nothing applied.
    MODE_NOT_CONFIGURED = 8,   // Not the config's mode; nothing applied.
    MARKET_DATA_REFUSED = 9,   // The port refused an event (counted).
    FAIL_CLOSED = 10,          // The call ended in HALTED or DISABLED.
    JOURNAL_FAILED = 11,       // A record could not be appended (fail closed).
    RESOURCE_EXHAUSTED = 12,   // Memory ran out (fail closed).
    IDENTITY_EXHAUSTED = 13,   // A contract or intent ID counter ran out (fail closed).
    KILL_SWITCH_REFUSED = 14,  // The kill switch refused the latch reset.
    VENUE_UNAVAILABLE = 15,    // No PAPER venue, or the venue refused the call.
    EXPOSURE_UNKNOWN = 16,     // No price to value a position or working order.
};

inline constexpr std::uint8_t runner_error_count = 17;

constexpr std::string_view to_string(RunnerError v) noexcept
{
    switch (v) {
    case RunnerError::NOT_STARTED:
        return "NOT_STARTED";
    case RunnerError::ALREADY_STARTED:
        return "ALREADY_STARTED";
    case RunnerError::INVALID_CONFIG:
        return "INVALID_CONFIG";
    case RunnerError::CONFIG_REJECTED:
        return "CONFIG_REJECTED";
    case RunnerError::SELF_TEST_FAILED:
        return "SELF_TEST_FAILED";
    case RunnerError::WRONG_STATE:
        return "WRONG_STATE";
    case RunnerError::INVALID_OPERATOR:
        return "INVALID_OPERATOR";
    case RunnerError::INVALID_REASON:
        return "INVALID_REASON";
    case RunnerError::MODE_NOT_CONFIGURED:
        return "MODE_NOT_CONFIGURED";
    case RunnerError::MARKET_DATA_REFUSED:
        return "MARKET_DATA_REFUSED";
    case RunnerError::FAIL_CLOSED:
        return "FAIL_CLOSED";
    case RunnerError::JOURNAL_FAILED:
        return "JOURNAL_FAILED";
    case RunnerError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    case RunnerError::IDENTITY_EXHAUSTED:
        return "IDENTITY_EXHAUSTED";
    case RunnerError::KILL_SWITCH_REFUSED:
        return "KILL_SWITCH_REFUSED";
    case RunnerError::VENUE_UNAVAILABLE:
        return "VENUE_UNAVAILABLE";
    case RunnerError::EXPOSURE_UNKNOWN:
        return "EXPOSURE_UNKNOWN";
    }
    return "INVALID";
}

// The self-tests of start(), in the order they run. Numeric values may be
// reported; never change or reuse them.
enum class SelfTest : std::uint8_t {
    JOURNAL_WRITABLE = 0,        // The journal is not halted.
    LATCH_CLEAR = 1,             // The kill-switch latch is clear.
    INSTRUMENTS_SUBSCRIBED = 2,  // Every instrument subscribed on the market-data port.
    VENUE_READY = 3,             // PAPER: venue connected, engine available; SHADOW: port ready.
    XTS_REST_ROUND_TRIP = 4,     // Login and order book translated through the HTTP transport.
    XTS_STREAM_ROUND_TRIP =
        5,  // Subscription and CONNECTED stream through the Socket.IO transport.
};

inline constexpr std::size_t self_test_count = 6;

constexpr std::string_view to_string(SelfTest v) noexcept
{
    switch (v) {
    case SelfTest::JOURNAL_WRITABLE:
        return "JOURNAL_WRITABLE";
    case SelfTest::LATCH_CLEAR:
        return "LATCH_CLEAR";
    case SelfTest::INSTRUMENTS_SUBSCRIBED:
        return "INSTRUMENTS_SUBSCRIBED";
    case SelfTest::VENUE_READY:
        return "VENUE_READY";
    case SelfTest::XTS_REST_ROUND_TRIP:
        return "XTS_REST_ROUND_TRIP";
    case SelfTest::XTS_STREAM_ROUND_TRIP:
        return "XTS_STREAM_ROUND_TRIP";
    }
    return "INVALID";
}

// The outcome of each self-test; absent until it ran (the self-tests stop at
// the first failure).
struct SelfTestReport {
    std::array<std::optional<bool>, self_test_count> results{};

    bool passed() const noexcept
    {
        for (const auto& r : results) {
            if (!r || !*r) {
                return false;
            }
        }
        return true;
    }

    friend bool operator==(const SelfTestReport&, const SelfTestReport&) = default;
};

// The terms of one proposed order. The runner assigns the intent ID and
// contract header.
struct IntentProposal {
    domain::StrategyId strategy;
    domain::Side side;
    domain::Quantity quantity;
    domain::OrderType order_type;
    std::optional<domain::Price> limit_price;
    domain::TimeInForce time_in_force;

    friend bool operator==(const IntentProposal&, const IntentProposal&) = default;
};

// One RMS evaluation and what became of an approved request.
struct IntentRecord {
    domain::IntentId intent;
    domain::InstrumentId instrument;
    domain::GlobalTradingState trading_state;  // Passed to RMS.
    rms::EvaluationStatus status;
    std::optional<domain::RejectionCode> primary_code;
    domain::Timestamp evaluated_at;
    // APPROVED only: the client order ID of the issued request.
    std::optional<domain::OrderId> client_order_id;
    // APPROVED in PAPER only: what the orchestration engine did with it.
    std::optional<orchestration::SendRequestStatus> send_status;
    // APPROVED in SHADOW only: the request was withheld (never sent).
    bool withheld;

    friend bool operator==(const IntentRecord&, const IntentRecord&) = default;
};

inline constexpr std::size_t rejection_code_count = domain::all_rejection_codes.size();

struct RunnerSummary {
    std::uint64_t market_events = 0;  // Offered to on_market_event().
    std::uint64_t market_events_refused = 0;
    std::uint64_t heartbeats = 0;
    std::uint64_t market_states = 0;
    std::uint64_t intents = 0;  // Offered to evaluate_intent().
    std::uint64_t proposals_invalid = 0;
    std::uint64_t evaluations = 0;
    std::uint64_t approvals = 0;
    std::uint64_t rejections = 0;
    std::uint64_t evaluation_failures = 0;
    std::uint64_t requests_sent = 0;      // PAPER: SENT by the engine.
    std::uint64_t requests_not_sent = 0;  // PAPER: any other engine status.
    std::uint64_t requests_withheld = 0;  // SHADOW.
    std::array<std::uint64_t, rejection_code_count> rejections_by_primary_code{};
    std::uint64_t reconciliations = 0;
    std::uint64_t fail_closed_activations = 0;  // Kill-switch activations by the runner.
    std::uint64_t operator_halts = 0;
    std::uint64_t latch_resets = 0;
    std::uint64_t recoveries = 0;  // OPERATOR_RECOVERY inputs applied.
    std::uint64_t enables = 0;     // HUMAN_ENABLE inputs applied.
    std::uint64_t records_written = 0;
    std::uint64_t journal_failures = 0;
    std::uint64_t internal_failures = 0;

    friend bool operator==(const RunnerSummary&, const RunnerSummary&) = default;
};

// ---------------------------------------------------------------------------
// PlatformRunner
// ---------------------------------------------------------------------------

class RefusingExecutionPort;

class PlatformRunner {
  public:
    // Keeps references to everything passed by reference, which must outlive
    // the runner. The trading state machine starts in BOOT at one clock
    // reading. Nothing else happens until start().
    PlatformRunner(RunnerConfig config, audit::JournalWriter& journal, const domain::Clock& clock,
                   market_data::MarketDataPort& market, kill_switch::SecondarySink& secondary,
                   adapters::HttpTransportPort& rest_transport,
                   adapters::SocketIoTransportPort& stream_transport) noexcept;

    PlatformRunner(const PlatformRunner&) = delete;
    PlatformRunner& operator=(const PlatformRunner&) = delete;
    PlatformRunner(PlatformRunner&&) = delete;
    PlatformRunner& operator=(PlatformRunner&&) = delete;
    ~PlatformRunner();

    // BOOT -> SELF_TEST -> DATA_WARMUP (see the header comment).
    [[nodiscard]] std::optional<RunnerError> start() noexcept;

    // Applies and observes one market event (fed by the composition root).
    [[nodiscard]] std::optional<RunnerError>
    on_market_event(const domain::MarketEvent& event) noexcept;

    // Snapshots, warm-up, staleness and validity, and the PAPER engine poll.
    [[nodiscard]] std::optional<RunnerError> heartbeat() noexcept;

    // RECONCILING only (see the header comment).
    [[nodiscard]] std::optional<RunnerError> reconcile() noexcept;

    // One intent for `instrument` through RMS; PAPER, SHADOW, or HALTED (where
    // RMS rejects it).
    [[nodiscard]] std::optional<RunnerError>
    evaluate_intent(domain::InstrumentId instrument, const IntentProposal& proposal) noexcept;

    // PAPER only: the venue's responses for the next order it will receive
    // (sandbox::SyntheticXtsV2::script_order). VENUE_UNAVAILABLE otherwise.
    [[nodiscard]] std::optional<RunnerError>
    script_venue_order(domain::OrderId client_order_id, sandbox::XtsOrderScript script) noexcept;

    // PAPER only: the venue connection was lost or came back. A loss applies
    // the engine's DISCONNECT handling (fail closed, EXECUTION_DISCONNECT).
    [[nodiscard]] std::optional<RunnerError> venue_disconnected() noexcept;
    [[nodiscard]] std::optional<RunnerError> venue_reconnected() noexcept;

    domain::GlobalTradingState trading_state() const noexcept { return trading_.state(); }
    const domain::TradingStateMachine& trading_state_machine() const noexcept { return trading_; }
    bool started() const noexcept { return started_; }
    // PAPER or SHADOW once the config is loaded.
    std::optional<domain::ReachableTradingState> mode() const noexcept { return mode_; }
    bool kill_switch_active() const noexcept;
    std::optional<domain::KillSwitchEpoch> kill_switch_epoch() const noexcept;
    std::optional<domain::FailClosedCause> kill_switch_cause() const noexcept;
    const SelfTestReport& self_tests() const noexcept { return self_tests_; }
    const RunnerSummary& summary() const noexcept { return summary_; }
    const std::vector<IntentRecord>& intents() const noexcept { return intents_; }
    const observability::ObservabilityCollector& observability() const noexcept
    {
        return collector_;
    }
    const std::vector<observability::Alert>& alerts() const noexcept { return alerts_.alerts(); }
    // PAPER only; nullptr otherwise.
    const orchestration::OrchestrationEngine* engine() const noexcept;
    const sandbox::SyntheticXtsV2* venue() const noexcept;
    // Calls to the SHADOW refusing port (0 in PAPER): every one is refused.
    std::uint64_t refused_venue_calls() const noexcept;
    const std::optional<rms::LoadedRiskConfig>& active_config() const noexcept { return loaded_; }

    // The operator status report (Gate 0 C5 status query): state, latch,
    // self-tests, counters, the intents, the alerts, and the observability
    // snapshot (with the rejection histogram), in a fixed order. nullopt if
    // memory runs out.
    [[nodiscard]] std::optional<std::string> status_report() const noexcept;

  private:
    friend class kill_switch::OperatorConsole;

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

    // Operator-control plane (OperatorConsole only).
    [[nodiscard]] std::optional<RunnerError> operator_halt(domain::OperatorId operator_id,
                                                           std::string_view reason) noexcept;
    [[nodiscard]] std::optional<RunnerError>
    reset_latch(const kill_switch::OperatorAuthority& authority, std::string_view reason) noexcept;
    [[nodiscard]] std::optional<RunnerError>
    operator_recovery(domain::OperatorId operator_id) noexcept;
    [[nodiscard]] std::optional<RunnerError> human_enable(domain::OperatorId operator_id,
                                                          domain::GlobalTradingState mode) noexcept;
    [[nodiscard]] std::optional<RunnerError> hard_stop(domain::OperatorId operator_id) noexcept;

    bool validate_config() const noexcept;
    std::optional<RunnerError> load_config(domain::Timestamp now) noexcept;
    std::optional<RunnerError> build_components(domain::Timestamp now) noexcept;
    std::optional<RunnerError> run_self_tests(domain::Timestamp now) noexcept;
    bool rest_round_trip() noexcept;
    bool stream_round_trip() noexcept;
    std::optional<RunnerError> fail_start(domain::TradingEvent event, RunnerError error,
                                          domain::Timestamp now) noexcept;
    std::optional<RunnerError> check_time(domain::Timestamp now) noexcept;
    std::optional<RunnerError> market_failure(market_data::MarketDataError error,
                                              domain::Timestamp now) noexcept;
    std::optional<RunnerError> warm_up(const domain::MarketState& state,
                                       domain::Timestamp now) noexcept;
    std::optional<RunnerError> poll_engine() noexcept;
    std::optional<RunnerError> evaluate(domain::InstrumentId instrument,
                                        const IntentProposal& proposal,
                                        const domain::MarketState& state,
                                        domain::Timestamp now) noexcept;
    std::optional<reconciliation::StateView> internal_view(domain::Timestamp now);
    std::optional<reconciliation::StateView> external_view(domain::Timestamp now);

    // Applies a non-trigger input, journals and observes the transition.
    void apply(const domain::TradingInput& input) noexcept;
    // Every fail-closed condition of the runner: the kill switch's activation
    // (or, before it exists, the trigger applied directly).
    void fail_closed(domain::FailClosedCause cause, domain::Timestamp now) noexcept;
    void after_activation(const kill_switch::ActivationReport& report) noexcept;
    // Metrics and counters of one activation, whoever raised it.
    void observe_activation(const kill_switch::ActivationReport& report) noexcept;
    // Observes the engine's own activation, if it raised one.
    void observe_engine() noexcept;
    bool append(const audit::JournalResult<audit::JournalEntry>& entry) noexcept;
    bool journal_transition(const domain::TradingTransition& transition) noexcept;
    std::optional<domain::ContractHeader> next_header(domain::Timestamp now) noexcept;
    bool halted_or_disabled() const noexcept;
    bool latch_capable() const noexcept { return kill_switch_.has_value(); }

    RunnerConfig config_;
    audit::JournalWriter& journal_;
    const domain::Clock& clock_;
    market_data::MarketDataPort& market_;
    adapters::HttpTransportPort& rest_transport_;
    adapters::SocketIoTransportPort& stream_transport_;

    domain::TradingStateMachine trading_;
    observability::RecordingAlertSink alerts_;
    observability::ObservabilityCollector collector_;
    EmergencyForwarder secondary_;

    std::optional<domain::ReachableTradingState> mode_;
    std::optional<domain::TimeReliabilityMonitor> time_;
    std::unique_ptr<RefusingExecutionPort> refusing_;
    std::optional<sandbox::SyntheticXtsV2> venue_;
    std::optional<kill_switch::KillSwitchController> kill_switch_;
    std::optional<orchestration::OrchestrationEngine> engine_;
    std::optional<reconciliation::ReconciliationEngine> reconciliation_;
    std::optional<rms::LoadedRiskConfig> loaded_;
    std::optional<rms::RiskEngine> rms_;

    bool started_ = false;
    SelfTestReport self_tests_;
    std::optional<std::uint64_t> next_contract_;
    std::optional<std::uint64_t> next_intent_;
    std::map<std::uint64_t, bool> warm_;            // Instrument -> fresh valid snapshot seen.
    std::map<std::uint64_t, domain::Price> marks_;  // Instrument -> last valid price.

    RunnerSummary summary_;
    std::vector<IntentRecord> intents_;
};

}  // namespace trading_platform::runner
