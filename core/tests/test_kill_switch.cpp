// Unit, property, and scenario tests for the kill switch (TPLAT-040): the
// latch and its activation from every source and every trading state; the
// journal order and the secondary sink; the PAPER/SHADOW cancel policy through
// the execution port (no order is ever sent); the human-only reset through
// OperatorAuthority and the two-step recovery; INV-13 as a property; every
// kill-switch-and-recovery.md section 2 scenario simulated with the real RMS,
// simulated matcher, order and trading state machines, time monitor, and
// reconciliation engine; coverage of every FailClosedCause; the payload
// encodings; and source scans. TPLAT-052 adds the latch-aware send gate: the
// latch epoch (create, every trip, every reset, exhaustion), the send matrix
// (latch x request epoch x trip time) with requests issued by the real RMS,
// BLOCKED_BY_KILL_SWITCH journaling and its secondary-sink path, in-flight
// orders at trip time, the blocked-send payload, compile-time negative
// controls, and the single-caller scan for ExecutionPort::submit().
// Self-contained and offline; no external test framework.
//
// Usage: kill_switch_test <repository root>
// The repository root is used only to read the runbook's scenario table and
// to scan the sources. All orders, scripts, configs, and views are synthetic
// and built in memory; the test writes no files. Checks are runtime code and
// are unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/adapters/simulated_matcher.hpp>
#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/memory_journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/order_state_machine.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/execution/execution_port.hpp>
#include <trading_platform/kill_switch/kill_switch.hpp>
#include <trading_platform/reconciliation/reconciliation_engine.hpp>
#include <trading_platform/rms/risk_config.hpp>
#include <trading_platform/rms/risk_engine.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace a = trading_platform::audit;
namespace ad = trading_platform::adapters;
namespace d = trading_platform::domain;
namespace ex = trading_platform::execution;
namespace ks = trading_platform::kill_switch;
namespace r = trading_platform::rms;
namespace rc = trading_platform::reconciliation;

// ---------------------------------------------------------------------------
// Stand-in for the operator-control plane
// ---------------------------------------------------------------------------

// No production file defines OperatorConsole (test_source_scan checks that);
// this test plays the operator-control plane, the only code that may create
// an OperatorAuthority.
namespace trading_platform::kill_switch {

class OperatorConsole {
  public:
    static std::optional<OperatorAuthority> authorize(domain::OperatorId id) noexcept
    {
        return OperatorAuthority::grant(id);
    }

    // Test only: an authority that bypasses grant(), so that reset()'s own
    // operator check (defence in depth) can be exercised.
    static OperatorAuthority unchecked(domain::OperatorId id) noexcept
    {
        return OperatorAuthority{id};
    }
};

}  // namespace trading_platform::kill_switch

namespace {

using E = ex::ExecutionError;
using KE = ks::KillSwitchError;
using Cause = d::FailClosedCause;
using Code = d::RejectionCode;
using S = d::OrderState;
using State = d::ReachableTradingState;
using G = d::GlobalTradingState;
using T = d::OrderEventType;
using TE = d::OrderTransitionEvent;
using TrE = d::TradingEvent;
using AT = d::AuditEventType;
using Src = ks::ActivationSource;
using Act = ks::KillSwitchAction;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Journaled numeric values never move.
static_assert(static_cast<int>(Src::OPERATOR_COMMAND) == 0);
static_assert(static_cast<int>(Src::FAIL_CLOSED_TRIGGER) == 1);
static_assert(static_cast<int>(Src::LOSS_LIMIT_BREACH) == 2);
static_assert(ks::activation_source_count == 3);
static_assert(static_cast<int>(Act::ACTIVATED) == 0);
static_assert(static_cast<int>(Act::CANCEL_SUMMARY) == 1);
static_assert(static_cast<int>(Act::RESET) == 2);
static_assert(ks::kill_switch_action_count == 3);
static_assert(static_cast<int>(KE::INVALID_OPERATOR) == 0);
static_assert(static_cast<int>(KE::KILL_SWITCH_ACTIVE) == 8);
static_assert(static_cast<int>(KE::EPOCH_EXHAUSTED) == 9);
static_assert(ks::kill_switch_error_count == 10);
static_assert(static_cast<int>(ks::SendRefusal::LATCH_SET) == 0);
static_assert(static_cast<int>(ks::SendRefusal::EPOCH_MISMATCH) == 1);
static_assert(ks::send_refusal_count == 2);
static_assert(static_cast<int>(ks::SendStatus::SENT) == 0);
static_assert(static_cast<int>(ks::SendStatus::BLOCKED) == 1);
static_assert(static_cast<int>(ks::SendStatus::NOT_REGISTERED) == 2);
static_assert(static_cast<int>(ks::SendStatus::PORT_REFUSED) == 3);
static_assert(ks::send_status_count == 4);
static_assert(ks::blocked_send_format_version == 1);
static_assert(ks::blocked_send_payload_bytes == 50);
static_assert(static_cast<int>(d::AuditEventType::BLOCKED_BY_KILL_SWITCH) == 16);
static_assert(static_cast<int>(d::OrderTransitionEvent::SEND_BLOCKED) == 24);
static_assert(ks::kill_switch_record_format_version == 1);
static_assert(ks::trading_transition_format_version == 1);
static_assert(ks::max_reason_bytes == 255);

constexpr bool names_complete()
{
    for (int v = 0; v < ks::activation_source_count; ++v) {
        if (ks::to_string(static_cast<Src>(v)) == "INVALID") {
            return false;
        }
    }
    for (int v = 0; v < ks::kill_switch_action_count; ++v) {
        if (ks::to_string(static_cast<Act>(v)) == "INVALID") {
            return false;
        }
    }
    for (int v = 0; v < ks::kill_switch_error_count; ++v) {
        if (ks::to_string(static_cast<KE>(v)) == "INVALID") {
            return false;
        }
    }
    for (int v = 0; v < ks::send_refusal_count; ++v) {
        if (ks::to_string(static_cast<ks::SendRefusal>(v)) == "INVALID") {
            return false;
        }
    }
    for (int v = 0; v < ks::send_status_count; ++v) {
        if (ks::to_string(static_cast<ks::SendStatus>(v)) == "INVALID") {
            return false;
        }
    }
    return ks::to_string(static_cast<Src>(ks::activation_source_count)) == "INVALID" &&
           ks::to_string(static_cast<Act>(ks::kill_switch_action_count)) == "INVALID" &&
           ks::to_string(static_cast<KE>(ks::kill_switch_error_count)) == "INVALID" &&
           ks::to_string(static_cast<ks::SendRefusal>(ks::send_refusal_count)) == "INVALID" &&
           ks::to_string(static_cast<ks::SendStatus>(ks::send_status_count)) == "INVALID";
}
static_assert(names_complete());

// Human-only re-enable, negative controls. Outside OperatorConsole nothing
// can create an OperatorAuthority: no default, value, or conversion
// constructor, and grant() is private.
static_assert(!std::is_default_constructible_v<ks::OperatorAuthority>);
static_assert(!std::is_constructible_v<ks::OperatorAuthority, d::OperatorId>);
static_assert(!std::is_constructible_v<ks::OperatorAuthority, std::uint64_t>);
static_assert(!std::is_convertible_v<d::OperatorId, ks::OperatorAuthority>);
static_assert(!std::is_convertible_v<std::uint64_t, ks::OperatorAuthority>);

template <typename A>
concept can_grant = requires(d::OperatorId id) { A::grant(id); };
static_assert(!can_grant<ks::OperatorAuthority>);

// reset() takes an OperatorAuthority; an OperatorId, an integer, or nothing
// does not do.
template <typename Arg>
concept can_reset_with = requires(ks::KillSwitchController& c, Arg arg,
                                  const d::TradingStateMachine& t) { c.reset(arg, "reason", t); };
static_assert(can_reset_with<const ks::OperatorAuthority&>);
static_assert(!can_reset_with<d::OperatorId>);
static_assert(!can_reset_with<std::uint64_t>);
static_assert(!can_reset_with<int>);

// One latch: the controller is neither default-constructible nor copyable.
static_assert(!std::is_default_constructible_v<ks::KillSwitchController>);
static_assert(!std::is_copy_constructible_v<ks::KillSwitchController>);
static_assert(!std::is_copy_assignable_v<ks::KillSwitchController>);

// Every controller call is noexcept.
static_assert(noexcept(std::declval<ks::KillSwitchController&>().activate_on_trigger(
    Cause::KILL_SWITCH, std::declval<d::TradingStateMachine&>())));
static_assert(noexcept(std::declval<ks::KillSwitchController&>().activate_by_operator(
    d::OperatorId{1}, "x", std::declval<d::TradingStateMachine&>())));
static_assert(noexcept(std::declval<ks::KillSwitchController&>().activate_on_loss_breach(
    std::declval<d::TradingStateMachine&>())));
static_assert(noexcept(std::declval<ks::KillSwitchController&>().request_cancels()));
static_assert(noexcept(std::declval<ks::KillSwitchController&>().reset(
    std::declval<const ks::OperatorAuthority&>(), "x",
    std::declval<const d::TradingStateMachine&>())));
static_assert(noexcept(std::declval<const ks::KillSwitchController&>().recovery_input(d::OperatorId{
    1})));
static_assert(noexcept(std::declval<ks::KillSwitchController&>().register_working_order(d::OrderId{
    1})));
static_assert(noexcept(std::declval<ks::KillSwitchController&>().order_terminal(d::OrderId{1})));
static_assert(noexcept(std::declval<ks::SecondarySink&>().record_emergency(
    std::declval<const ks::EmergencyRecord&>())));
static_assert(noexcept(ks::decode_trading_transition(std::span<const std::uint8_t>{})));
static_assert(noexcept(ks::decode_blocked_send(std::span<const std::uint8_t>{})));
static_assert(noexcept(
    std::declval<ks::KillSwitchController&>().send(std::declval<const d::ExecutionRequest&>())));
static_assert(noexcept(std::declval<ks::KillSwitchController&>().order_acknowledged(d::OrderId{
    1})));
static_assert(noexcept(std::declval<const ks::KillSwitchController&>().epoch()));
static_assert(noexcept(std::declval<ks::KillSwitchController&>().cancel_rejected(d::OrderId{1})));

// TPLAT-052 negative controls (D20), checked by the compiler.
//
// The latch epoch has no default and no implicit conversion: every holder
// names it, so RiskInputs and a request cannot be built without one.
static_assert(!std::is_default_constructible_v<d::KillSwitchEpoch>);
static_assert(!std::is_convertible_v<std::uint64_t, d::KillSwitchEpoch>);
static_assert(!std::is_constructible_v<d::KillSwitchEpoch, double>);
static_assert(std::is_constructible_v<d::KillSwitchEpoch, std::uint64_t>);
static_assert(!d::KillSwitchEpoch{0}.is_valid() && d::KillSwitchEpoch{1}.is_valid());
static_assert(d::KillSwitchEpoch{1}.next() == d::KillSwitchEpoch{2});
static_assert(!d::KillSwitchEpoch{~std::uint64_t{0}}.next().has_value());
static_assert(std::is_same_v<decltype(r::RiskInputs::kill_switch_epoch), d::KillSwitchEpoch>);
static_assert(
    std::is_same_v<decltype(std::declval<const d::ExecutionRequest&>().kill_switch_epoch()),
                   d::KillSwitchEpoch>);
// The only issue() takes the epoch (taking its address fails if overloaded).
static_assert(std::is_same_v<decltype(&d::ExecutionRequest::issue),
                             d::Result<d::ExecutionRequest> (*)(
                                 d::ExecutionIssuanceKey, d::ContractHeader, d::OrderId,
                                 const d::RiskDecision&, d::KillSwitchEpoch, d::Timestamp)>);
static_assert(std::is_same_v<decltype(std::declval<const ks::KillSwitchController&>().epoch()),
                             d::KillSwitchEpoch>);

// send() takes a domain::ExecutionRequest and nothing else.
template <typename Arg>
concept can_send_with = requires(ks::KillSwitchController& c, Arg arg) { c.send(arg); };
static_assert(can_send_with<const d::ExecutionRequest&>);
static_assert(can_send_with<d::ExecutionRequest>);
static_assert(!can_send_with<d::OrderIntent>);
static_assert(!can_send_with<d::RiskDecision>);
static_assert(!can_send_with<d::OrderTerms>);
static_assert(!can_send_with<const d::ExecutionRequest*>);
static_assert(!can_send_with<std::optional<d::ExecutionRequest>>);
static_assert(!can_send_with<d::OrderId>);
static_assert(std::is_same_v<decltype(std::declval<ks::KillSwitchController&>().send(
                                 std::declval<const d::ExecutionRequest&>())),
                             ks::SendResult>);

// create() needs a latch epoch.
template <typename... Args>
concept can_create_with = requires(Args... args) { ks::KillSwitchController::create(args...); };
static_assert(can_create_with<a::JournalWriter&, ex::ExecutionPort&, ks::SecondarySink&,
                              const d::Clock&, d::ProducerId, d::KillSwitchEpoch>);
static_assert(!can_create_with<a::JournalWriter&, ex::ExecutionPort&, ks::SecondarySink&,
                               const d::Clock&, d::ProducerId>);
static_assert(!can_create_with<a::JournalWriter&, ex::ExecutionPort&, ks::SecondarySink&,
                               const d::Clock&, d::ProducerId, std::uint64_t>);

// ---------------------------------------------------------------------------
// Minimal test harness
// ---------------------------------------------------------------------------

int g_failures = 0;
int g_checks = 0;

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
    }
}

std::string describe(const std::optional<KE>& error)
{
    return error ? std::string{ks::to_string(*error)} : std::string{"accepted"};
}

void expect_ks_error(const std::optional<KE>& got, KE want, std::string_view what)
{
    check(got == want, std::string{what} + ": expected " + std::string{ks::to_string(want)} +
                           ", got " + describe(got));
}

void expect_ks_ok(const std::optional<KE>& got, std::string_view what)
{
    check(!got.has_value(), std::string{what} + ": expected accepted, got " + describe(got));
}

void expect_accepted(const std::optional<E>& got, std::string_view what)
{
    check(!got.has_value(), std::string{what} + ": expected accepted, got " +
                                (got ? std::string{ex::to_string(*got)} : std::string{"accepted"}));
}

// Causes and runbook rows simulated by the scenario tests.
std::set<Cause> g_causes_covered;
std::set<std::string> g_runbook_rows_covered;

// ---------------------------------------------------------------------------
// Fixtures (synthetic data only; no real limits, accounts, or venues)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_time = 1'700'000'000'000'000'000;
constexpr std::int64_t sec = 1'000'000'000;
constexpr std::int64_t ms = 1'000'000;
constexpr std::int64_t price_units = 1'000'000;  // 100.0000

constexpr d::ProducerId platform_source{501};
constexpr d::ProducerId venue_source{502};
constexpr d::ProducerId ks_producer{66};
constexpr d::OperatorId operator_id{31};
constexpr d::InstrumentId inst_a{101};

d::Timestamp at(std::int64_t offset) { return d::Timestamp{base_time + offset}; }

d::Price px(std::int64_t units) { return d::Price::from_units(units); }

d::Money no_money() { return d::Money::from_units(0); }

d::ContractHeader header(std::uint64_t n, d::Timestamp when)
{
    return d::ContractHeader::create(d::ContractId{n}, d::ProducerId{900}, d::SequenceNumber{n},
                                     when)
        .value();
}

r::RiskConfig risk_config()
{
    r::RiskConfig c;
    c.version = d::ConfigVersion::create("RISK-KILL-1");
    c.schema_version = r::risk_config_schema_version;
    c.mode = State::PAPER;
    c.effective_from = d::Timestamp{base_time - 3'600 * sec};
    c.change_record_id = r::ChangeRecordId::create("CR-KILL-1");
    c.allowed_modes = std::vector<State>{State::PAPER, State::SHADOW};
    c.allowed_instruments = std::vector<d::InstrumentId>{inst_a};
    c.allowed_strategies = std::vector<d::StrategyId>{d::StrategyId{5}};
    c.allowed_order_types = std::vector<d::OrderType>{d::OrderType::LIMIT};
    c.max_market_data_age = d::Duration{sec};
    c.max_price_deviation_bps = 500u;
    c.min_order_quantity = d::Quantity{1};
    c.max_order_quantity = d::Quantity{1000};
    c.lot_size = d::Quantity{1};
    c.max_order_notional = *d::Money::parse("50000");
    c.max_open_orders = 50u;
    c.max_orders_per_window = 100u;
    c.order_rate_window = d::Duration{sec};
    c.max_position = d::Quantity{500};
    c.max_gross_exposure = *d::Money::parse("200000");
    c.max_net_exposure = *d::Money::parse("100000");
    c.max_daily_loss = *d::Money::parse("10000");
    c.max_drawdown = *d::Money::parse("20000");
    c.loss_breach_policy = r::LossBreachPolicy::REDUCE_ONLY;
    c.min_margin_buffer = *d::Money::parse("100");
    c.decision_ttl = d::Duration{5 * sec};
    c.checksum = r::compute_config_checksum(c);
    return c;
}

d::ConfigRecord record_of(const r::RiskConfig& c)
{
    return d::ConfigRecord{*c.version, *c.checksum};
}

constexpr r::EngineIdentity rms_identity{d::ProducerId{77}, d::ContractId{1'000},
                                         d::SequenceNumber{1}, d::RiskDecisionId{5'000},
                                         d::OrderId{9'000}};
constexpr ad::SimulatedMatcherIdentity sim_identity{venue_source, d::ContractId{50'000},
                                                    d::SequenceNumber{1}};
constexpr rc::EngineIdentity recon_identity{d::ProducerId{88}, d::ContractId{70'000},
                                            d::SequenceNumber{1}};
constexpr rc::ReconciliationPolicy recon_policy{d::Duration{sec}};

ad::ScriptedEvent sig(std::int64_t delay, T type)
{
    return ad::ScriptedEvent::signal(d::Duration{delay}, type);
}

// A working order that the venue acknowledges and whose cancel it confirms.
ad::OrderScript cancellable_script()
{
    return ad::OrderScript{{sig(1 * ms, T::ACK)},
                           std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_CONFIRMED)},
                           ad::SubmitFate::DELIVERED};
}

// The order state machine input for a venue event (orchestration mapping, as
// in reconciliation_test).
d::OrderInput to_input(const d::OrderEvent& e)
{
    const d::Timestamp when = e.event_time();
    switch (e.type()) {
    case T::ACK:
        return d::OrderInput::signal(TE::ACK, when);
    case T::REJECT:
        return d::OrderInput::signal(TE::VENUE_REJECT, when);
    case T::PARTIAL_FILL:
        return d::OrderInput::fill(TE::PARTIAL_FILL, e.fill_quantity(), when);
    case T::FULL_FILL:
        return d::OrderInput::fill(TE::FULL_FILL, e.fill_quantity(), when);
    case T::CANCEL_CONFIRMED:
        return d::OrderInput::signal(TE::CANCEL_CONFIRMED, when);
    case T::CANCEL_REJECTED:
        return d::OrderInput::signal(TE::CANCEL_REJECTED_FILLED, when);
    case T::EXPIRY:
        return d::OrderInput::signal(TE::EXPIRY, when);
    case T::SEND_UNKNOWN:
        return d::OrderInput::signal(TE::SEND_OUTCOME_UNKNOWN, when);
    }
    return d::OrderInput{static_cast<TE>(255), when, std::nullopt, std::nullopt, std::nullopt};
}

bool has_code(const r::RiskEvaluationResult& res, Code code)
{
    if (!res.decision) {
        return false;
    }
    const d::RiskDecision& dec = *res.decision;
    return dec.primary_code() == code ||
           std::find(dec.secondary_codes().begin(), dec.secondary_codes().end(), code) !=
               dec.secondary_codes().end();
}

bool blocked(const r::RiskEvaluationResult& res)
{
    return res.status != r::EvaluationStatus::APPROVED && !res.request.has_value();
}

// A trading state machine brought to `target` through the table at at(0).
d::TradingStateMachine machine_in(State target)
{
    const bool replay = target == State::REPLAY;
    auto m = d::TradingStateMachine::start(
        replay ? d::StartupMode::REPLAY : d::StartupMode::MARKET_DATA, at(0));
    const auto go = [&m](const d::TradingInput& in) { (void)m.apply(in); };
    if (target == State::BOOT) {
        return m;
    }
    if (target == State::DISABLED) {
        go(d::TradingInput::operator_action(TrE::OPERATOR_HARD_STOP, operator_id, at(0)));
        return m;
    }
    go(d::TradingInput::signal(TrE::CONFIG_LOADED, at(0)));
    if (target == State::SELF_TEST) {
        return m;
    }
    go(d::TradingInput::signal(TrE::SELF_TESTS_PASSED, at(0)));
    if (target == State::DATA_WARMUP || target == State::REPLAY) {
        return m;
    }
    go(d::TradingInput::signal(TrE::WARMUP_COMPLETE, at(0)));
    if (target == State::RECONCILING) {
        return m;
    }
    go(d::TradingInput::signal(TrE::RECONCILIATION_MATCH, at(0)));
    const G mode = target == State::SHADOW ? G::SHADOW : G::PAPER;
    go(d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id, mode, at(0)));
    if (target == State::HALTED) {
        go(d::TradingInput::trigger(Cause::MARKET_DATA_INVALID, at(0)));
    }
    return m;
}

// ---------------------------------------------------------------------------
// Fakes
// ---------------------------------------------------------------------------

class FakeSink final : public ks::SecondarySink {
  public:
    void record_emergency(const ks::EmergencyRecord& record) noexcept override
    {
        try {
            records_.push_back(record);
        } catch (...) {
            ++dropped_;
        }
    }

    const std::vector<ks::EmergencyRecord>& records() const { return records_; }
    int dropped() const { return dropped_; }

  private:
    std::vector<ks::EmergencyRecord> records_;
    int dropped_ = 0;
};

// Records every port call; cancels fail with `fail_with` when set, and sends
// with `submit_with` (ADAPTER_FAILED unless changed). It also records how
// many journal records existed at each cancel (journal first).
class RecordingPort final : public ex::ExecutionPort {
  public:
    explicit RecordingPort(const a::MemoryJournal* journal = nullptr) : journal_{journal} {}

    [[nodiscard]] std::optional<E> submit(const d::ExecutionRequest& request) noexcept override
    {
        ++submits_;
        try {
            submitted_.push_back(request.client_order_id());
        } catch (...) {
        }
        return submit_with_;
    }

    [[nodiscard]] std::optional<E> request_cancel(d::OrderId client_order_id) noexcept override
    {
        cancels_.push_back(client_order_id);
        records_at_cancel_.push_back(journal_ ? journal_->head().record_count : 0u);
        return fail_with_;
    }

    [[nodiscard]] ex::EventBatch advance_to(d::Timestamp) noexcept override
    {
        return ex::EventBatch{std::vector<d::OrderEvent>{}};
    }

    void fail_with(std::optional<E> error) { fail_with_ = error; }
    void submit_with(std::optional<E> error) { submit_with_ = error; }
    std::uint64_t submits() const { return submits_; }
    const std::vector<d::OrderId>& submitted() const { return submitted_; }
    const std::vector<d::OrderId>& cancels() const { return cancels_; }
    const std::vector<std::uint64_t>& records_at_cancel() const { return records_at_cancel_; }

  private:
    const a::MemoryJournal* journal_;
    std::optional<E> fail_with_;
    std::optional<E> submit_with_ = E::ADAPTER_FAILED;
    std::uint64_t submits_ = 0;
    std::vector<d::OrderId> submitted_;
    std::vector<d::OrderId> cancels_;
    std::vector<std::uint64_t> records_at_cancel_;
};

// Counts every call through the port (as in reconciliation_test).
class CountingPort final : public ex::ExecutionPort {
  public:
    void wrap(ex::ExecutionPort& inner) { inner_ = &inner; }

    [[nodiscard]] std::optional<E> submit(const d::ExecutionRequest& request) noexcept override
    {
        ++submits_;
        return inner_->submit(request);
    }

    [[nodiscard]] std::optional<E> request_cancel(d::OrderId client_order_id) noexcept override
    {
        ++cancels_;
        return inner_->request_cancel(client_order_id);
    }

    [[nodiscard]] ex::EventBatch advance_to(d::Timestamp now) noexcept override
    {
        return inner_->advance_to(now);
    }

    std::uint64_t submits() const noexcept { return submits_; }
    std::uint64_t cancels() const noexcept { return cancels_; }

  private:
    ex::ExecutionPort* inner_ = nullptr;
    std::uint64_t submits_ = 0;
    std::uint64_t cancels_ = 0;
};

// The kill-switch records in a journal, in order.
std::vector<a::JournalRecord> ks_records_of(const a::MemoryJournal& journal)
{
    std::vector<a::JournalRecord> out;
    const auto all = journal.read_all();
    check(all.has_value(), "journal verifies");
    if (!all.has_value()) {
        return out;
    }
    for (const a::JournalRecord& rec : all.value()) {
        if (rec.producer == ks_producer) {
            out.push_back(rec);
        }
    }
    return out;
}

// A controller on a recording port, for the unit tests. Its latch epoch
// starts at 1.
struct Unit {
    a::MemoryJournal journal;
    d::ManualClock clock{at(0)};
    RecordingPort port{&journal};
    FakeSink sink;
    std::optional<ks::KillSwitchController> ctl = ks::KillSwitchController::create(
        journal, port, sink, clock, ks_producer, d::KillSwitchEpoch{1});
};

// Issues real ExecutionRequests through the RMS at a chosen latch epoch, as
// orchestration would (TPLAT-052). RMS has its own journal and clock, apart
// from the controller's; each intent is evaluated one second after the last,
// so the rate window stays clear.
class Requests {
  public:
    Requests()
        : clock_{at(0)},
          rms_{journal_, clock_, risk_config(), record_of(risk_config()), rms_identity}
    {
    }
    Requests(const Requests&) = delete;
    Requests& operator=(const Requests&) = delete;

    d::ExecutionRequest issue(std::uint64_t intent, d::KillSwitchEpoch epoch)
    {
        clock_.set_time(at(static_cast<std::int64_t>(intent) * sec));
        const d::Timestamp now = clock_.peek();
        const auto terms =
            d::OrderTerms::create(inst_a, d::StrategyId{5}, d::Side::BUY, d::Quantity{10},
                                  d::OrderType::LIMIT, px(price_units), d::TimeInForce::DAY)
                .value();
        const auto order_intent =
            d::OrderIntent::create(header(intent * 10 + 1, now), d::IntentId{intent}, terms)
                .value();
        const auto market =
            d::MarketState::create(header(intent * 10 + 2, now), inst_a, px(price_units), now,
                                   d::Duration{0}, d::MarketValidity{true, true, true})
                .value();
        const auto position = d::PositionSnapshot::create(
                                  header(intent * 10 + 3, now), inst_a, d::PositionSource::INTERNAL,
                                  d::Quantity{0}, 0u, no_money(), no_money(), now)
                                  .value();
        const r::RiskInputs inputs{
            .intent = order_intent,
            .market = market,
            .position = position,
            .working_buy_quantity = d::Quantity{0},
            .working_sell_quantity = d::Quantity{0},
            .open_order_count = 0u,
            .unresolved_order_count = 0u,
            .live_client_order_ids = std::span<const d::OrderId>{},
            .gross_exposure = no_money(),
            .net_exposure = no_money(),
            .daily_loss = no_money(),
            .drawdown = no_money(),
            .margin = r::MarginView{*d::Money::parse("1000000"), *d::Money::parse("1000")},
            .kill_switch_active = false,
            .kill_switch_epoch = epoch,
            .execution_health = r::ExecutionHealth::HEALTHY,
            .time_health = d::TimeHealth::RELIABLE,
        };
        const auto res = rms_.evaluate_order(inputs, State::PAPER);
        check(res.status == r::EvaluationStatus::APPROVED && res.request.has_value(),
              "requests: RMS approves intent " + std::to_string(intent));
        check(res.request && res.request->kill_switch_epoch() == epoch,
              "requests: the request carries the epoch RMS saw");
        return *res.request;
    }

  private:
    a::MemoryJournal journal_;
    d::ManualClock clock_;
    r::RiskEngine rms_;
};

// The BLOCKED_BY_KILL_SWITCH records of a journal, decoded.
std::vector<ks::BlockedSendRecord> blocked_records_of(const a::MemoryJournal& journal)
{
    std::vector<ks::BlockedSendRecord> out;
    for (const a::JournalRecord& rec : ks_records_of(journal)) {
        if (rec.type == AT::BLOCKED_BY_KILL_SWITCH) {
            const auto decoded = ks::decode_blocked_send(rec.payload);
            check(decoded.has_value(), "blocked record decodes");
            if (decoded) {
                out.push_back(*decoded);
            }
        }
    }
    return out;
}

std::optional<ks::OperatorAuthority> authority(d::OperatorId id = operator_id)
{
    return ks::OperatorConsole::authorize(id);
}

// ---------------------------------------------------------------------------
// World: RMS, simulated matcher, order and trading state machines, and the
// kill switch, wired as orchestration would wire them
// ---------------------------------------------------------------------------

struct Conditions {
    std::int64_t market_age = 0;
    d::Money daily_loss = d::Money::from_units(0);
    d::TimeHealth time_health = d::TimeHealth::RELIABLE;
    // The trading state passed to RMS; the machine's state if empty.
    std::optional<State> state;
    // The latch epoch passed to RMS; the controller's if empty.
    std::optional<d::KillSwitchEpoch> epoch;
};

class World {
  public:
    explicit World(r::RiskConfig config = risk_config(), bool to_paper = true)
        : clock_{at(0)},
          rms_{journal_, clock_, std::move(config), record_of(risk_config()), rms_identity},
          matcher_{ad::SimulatedMatcher::create(clock_, sim_identity)},
          ks_{ks::KillSwitchController::create(journal_, port_, sink_, clock_, ks_producer,
                                               d::KillSwitchEpoch{1})},
          trading_{d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0))}
    {
        check(matcher_.has_value(), "world: matcher created");
        check(ks_.has_value(), "world: kill switch created");
        port_.wrap(*matcher_);
        if (to_paper) {
            bring_up();
        }
    }
    World(const World&) = delete;
    World& operator=(const World&) = delete;

    d::ManualClock& clock() { return clock_; }
    a::MemoryJournal& journal() { return journal_; }
    ad::SimulatedMatcher& matcher() { return *matcher_; }
    CountingPort& port() { return port_; }
    FakeSink& sink() { return sink_; }
    ks::KillSwitchController& kill() { return *ks_; }
    d::TradingStateMachine& trading() { return trading_; }
    const d::OrderStateMachine& machine(std::uint64_t id) const { return machines_.at(id); }
    const std::vector<d::OrderEvent>& delivered() const { return delivered_; }
    const r::RiskEngine& rms() const { return rms_; }

    void set_time(std::int64_t offset) { clock_.set_time(at(offset)); }

    void bring_up()
    {
        const d::Timestamp now = clock_.peek();
        (void)trading_.apply(d::TradingInput::signal(TrE::CONFIG_LOADED, now));
        (void)trading_.apply(d::TradingInput::signal(TrE::SELF_TESTS_PASSED, now));
        (void)trading_.apply(d::TradingInput::signal(TrE::WARMUP_COMPLETE, now));
        (void)trading_.apply(d::TradingInput::signal(TrE::RECONCILIATION_MATCH, now));
        (void)trading_.apply(
            d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id, G::PAPER, now));
        check(trading_.reachable_state() == State::PAPER, "world: brought up to PAPER");
    }

    // One RMS evaluation; kill_switch_active and kill_switch_epoch come from
    // the latch.
    r::RiskEvaluationResult evaluate(std::uint64_t intent, const Conditions& c = {})
    {
        const d::Timestamp now = clock_.peek();
        const auto terms =
            d::OrderTerms::create(inst_a, d::StrategyId{5}, d::Side::BUY, d::Quantity{10},
                                  d::OrderType::LIMIT, px(price_units), d::TimeInForce::DAY)
                .value();
        const auto order_intent =
            d::OrderIntent::create(header(intent * 10 + 1, now), d::IntentId{intent}, terms)
                .value();
        const auto market =
            d::MarketState::create(header(intent * 10 + 2, now), inst_a, px(price_units), now,
                                   d::Duration{c.market_age}, d::MarketValidity{true, true, true})
                .value();
        const auto position = d::PositionSnapshot::create(
                                  header(intent * 10 + 3, now), inst_a, d::PositionSource::INTERNAL,
                                  d::Quantity{0}, 0u, no_money(), no_money(), now)
                                  .value();
        std::uint32_t open = 0;
        std::uint32_t unresolved = 0;
        std::vector<d::OrderId> live;
        for (const auto& [id, m] : machines_) {
            if (d::is_terminal(m.state())) {
                continue;
            }
            ++open;
            live.push_back(d::OrderId{id});
            if (rc::is_unresolved(m.state())) {
                ++unresolved;
            }
        }
        const r::RiskInputs inputs{
            .intent = order_intent,
            .market = market,
            .position = position,
            .working_buy_quantity = d::Quantity{0},
            .working_sell_quantity = d::Quantity{0},
            .open_order_count = open,
            .unresolved_order_count = unresolved,
            .live_client_order_ids = std::span<const d::OrderId>{live},
            .gross_exposure = no_money(),
            .net_exposure = no_money(),
            .daily_loss = c.daily_loss,
            .drawdown = no_money(),
            .margin = r::MarginView{*d::Money::parse("1000000"), *d::Money::parse("1000")},
            .kill_switch_active = ks_->is_active(),
            .kill_switch_epoch = c.epoch.value_or(ks_->epoch()),
            .execution_health = r::ExecutionHealth::HEALTHY,
            .time_health = c.time_health,
        };
        return rms_.evaluate_order(inputs, c.state.value_or(trading_.reachable_state()));
    }

    // The production send path (TPLAT-052): the order state machine and the
    // script for an approved request, then the kill-switch send gate, and
    // the order state machine input for its answer.
    ks::SendResult gate_send(const d::ExecutionRequest& request,
                             ad::OrderScript script = cancellable_script())
    {
        const std::uint64_t id = request.client_order_id().value();
        if (!machines_.contains(id)) {
            auto m = d::OrderStateMachine::create(request.client_order_id(), request.terms(),
                                                  clock_.peek())
                         .value();
            (void)m.apply(d::OrderInput::signal(TE::RMS_APPROVE, clock_.peek()));
            machines_.emplace(id, std::move(m));
            expect_accepted(matcher_->script_order(request.client_order_id(), std::move(script)),
                            "gate: script for order " + std::to_string(id));
        }
        const ks::SendResult sent = ks_->send(request);
        switch (sent.status) {
        case ks::SendStatus::SENT:
            (void)apply(id, d::OrderInput::signal(TE::SEND_ACCEPTED, clock_.peek()));
            break;
        case ks::SendStatus::BLOCKED:
            (void)apply(id, d::OrderInput::signal(TE::SEND_BLOCKED, clock_.peek()));
            break;
        case ks::SendStatus::NOT_REGISTERED:
        case ks::SendStatus::PORT_REFUSED:
            break;
        }
        return sent;
    }

    // Orchestration's bookkeeping for in-flight orders at a trip (ADR-0003
    // D11): SEND_OUTCOME_UNKNOWN; the query is TPLAT-053's.
    void in_flight_unknown(const ks::CancelSummary& summary)
    {
        for (const d::OrderId id : summary.in_flight_sent) {
            (void)apply(id.value(), d::OrderInput::signal(TE::SEND_OUTCOME_UNKNOWN, clock_.peek()));
        }
        for (const ks::CancelFailure& f : summary.in_flight_failures) {
            (void)apply(f.client_order_id.value(),
                        d::OrderInput::signal(TE::SEND_OUTCOME_UNKNOWN, clock_.peek()));
        }
    }

    // RMS evaluation; if approved, the order state machine, the script, the
    // send through the counting port, and the kill-switch registration.
    std::optional<std::uint64_t> order(std::uint64_t intent,
                                       ad::OrderScript script = cancellable_script())
    {
        const auto result = evaluate(intent);
        if (result.status != r::EvaluationStatus::APPROVED || !result.request) {
            return std::nullopt;
        }
        const d::ExecutionRequest& request = *result.request;
        const std::uint64_t id = request.client_order_id().value();
        auto m =
            d::OrderStateMachine::create(request.client_order_id(), request.terms(), clock_.peek())
                .value();
        (void)m.apply(d::OrderInput::signal(TE::RMS_APPROVE, clock_.peek()));
        machines_.emplace(id, std::move(m));
        expect_accepted(matcher_->script_order(request.client_order_id(), std::move(script)),
                        "script for order " + std::to_string(id));
        const auto sent = port_.submit(request);
        expect_accepted(sent, "send of order " + std::to_string(id));
        if (!sent) {
            (void)apply(id, d::OrderInput::signal(TE::SEND_ACCEPTED, clock_.peek()));
            expect_ks_ok(ks_->register_working_order(request.client_order_id()),
                         "register order " + std::to_string(id));
        }
        return id;
    }

    // Steps the matcher and applies every returned event; terminal orders
    // leave the kill-switch registry.
    std::optional<E> step()
    {
        const ex::EventBatch batch = port_.advance_to(clock_.peek());
        if (!batch.has_value()) {
            return batch.error();
        }
        for (const d::OrderEvent& e : batch.events()) {
            delivered_.push_back(e);
            const std::uint64_t id = e.client_order_id().value();
            if (machines_.contains(id)) {
                (void)apply(id, to_input(e));
                // The venue holds the order: no longer in flight (TPLAT-052).
                if (e.type() == T::ACK || d::is_fill(e.type())) {
                    (void)ks_->order_acknowledged(e.client_order_id());
                }
                if (d::is_terminal(machines_.at(id).state())) {
                    (void)ks_->order_terminal(e.client_order_id());
                }
            }
        }
        return std::nullopt;
    }

    // Orchestration's bookkeeping for the cancels the kill switch sent.
    void cancels_sent(const ks::CancelSummary& summary)
    {
        for (const d::OrderId id : summary.sent_orders) {
            if (machines_.contains(id.value())) {
                (void)apply(id.value(), d::OrderInput::signal(TE::CANCEL_APPROVED, clock_.peek()));
                (void)apply(id.value(), d::OrderInput::signal(TE::CANCEL_SENT, clock_.peek()));
            }
        }
    }

    d::OrderTransition apply(std::uint64_t id, const d::OrderInput& input)
    {
        return machines_.at(id).apply(input);
    }

    // The venue connection drops: non-terminal orders to
    // RECONCILIATION_REQUIRED.
    void drop_connection()
    {
        expect_accepted(matcher_->disconnect(), "disconnect");
        for (auto& [id, m] : machines_) {
            if (!d::is_terminal(m.state())) {
                (void)m.apply(d::OrderInput::signal(TE::DISCONNECT, clock_.peek()));
            }
        }
    }

  private:
    a::MemoryJournal journal_;
    d::ManualClock clock_;
    r::RiskEngine rms_;
    std::optional<ad::SimulatedMatcher> matcher_;
    CountingPort port_;
    FakeSink sink_;
    std::optional<ks::KillSwitchController> ks_;
    d::TradingStateMachine trading_;
    std::map<std::uint64_t, d::OrderStateMachine> machines_;
    std::vector<d::OrderEvent> delivered_;
};

// The checks every activation must pass: latch set, trading state fails
// closed, no order sent, and RMS rejects every new intent with RMS_KILL_SWITCH
// (also with the trading state forced to PAPER: the latch alone blocks).
void expect_halted(World& w, const ks::ActivationReport& rep, Cause cause, G expected_state,
                   std::uint64_t submits_before, std::uint64_t probe_intent, std::string_view label)
{
    const std::string l{label};
    check(w.kill().is_active(), l + ": latch set");
    check(w.kill().activated_at().has_value() && w.kill().cause().has_value(),
          l + ": activation time and cause kept");
    check(rep.cause == cause, l + ": cause " + std::string{d::to_string(cause)});
    check(rep.transition.input == d::TradingInput::trigger(cause, rep.at),
          l + ": FAIL_CLOSED_TRIGGER applied with the cause");
    check(w.trading().state() == expected_state && rep.transition.to == expected_state,
          l + ": trading state " + std::string{d::to_string(expected_state)} + ", got " +
              std::string{d::to_string(w.trading().state())});
    check(w.port().submits() == submits_before, l + ": no order sent");
    const auto res = w.evaluate(probe_intent);
    check(blocked(res), l + ": new intent rejected");
    check(has_code(res, Code::RMS_KILL_SWITCH), l + ": RMS_KILL_SWITCH recorded");
    const auto forced = w.evaluate(probe_intent + 1, Conditions{.state = State::PAPER});
    check(blocked(forced) && forced.decision &&
              forced.decision->primary_code() == Code::RMS_KILL_SWITCH,
          l + ": in PAPER the latch alone rejects (primary RMS_KILL_SWITCH)");
    g_causes_covered.insert(cause);
}

// The three records of an activation, in order, from `first` on.
void expect_activation_records(const std::vector<a::JournalRecord>& recs, std::size_t first,
                               Src source, Cause cause, G before, G after, std::string_view label)
{
    const std::string l{label};
    check(recs.size() >= first + 3, l + ": three kill-switch records journaled");
    if (recs.size() < first + 3) {
        return;
    }
    const AT expected_type = source == Src::OPERATOR_COMMAND ? AT::OPERATOR_ACTION : AT::ALERT;
    check(recs[first].type == expected_type, l + ": activation record type");
    const auto act = ks::decode_kill_switch_record(recs[first].payload);
    check(act.has_value() && act->action == Act::ACTIVATED && act->source == source &&
              act->cause == cause && act->state_before == before && act->state_after == after,
          l + ": activation record contents");
    check(recs[first + 1].type == AT::TRADING_STATE_TRANSITION, l + ": transition record type");
    const auto tr = ks::decode_trading_transition(recs[first + 1].payload);
    check(tr.has_value() && tr->from == before && tr->to == after &&
              tr->input.event == TrE::FAIL_CLOSED_TRIGGER && tr->input.cause == cause,
          l + ": transition record contents");
    check(recs[first + 2].type == AT::ALERT, l + ": alert record type");
    const auto alert = ks::decode_kill_switch_record(recs[first + 2].payload);
    check(alert.has_value() && alert->action == Act::CANCEL_SUMMARY && alert->cause == cause &&
              alert->state_before == after && alert->state_after == after,
          l + ": alert record contents");
}

// ---------------------------------------------------------------------------
// Unit tests
// ---------------------------------------------------------------------------

void test_create_and_initial_state()
{
    a::MemoryJournal journal;
    d::ManualClock clock{at(0)};
    RecordingPort port;
    FakeSink sink;
    check(!ks::KillSwitchController::create(journal, port, sink, clock, d::ProducerId{0},
                                            d::KillSwitchEpoch{1}),
          "create: producer zero refused");
    check(!ks::KillSwitchController::create(journal, port, sink, clock, ks_producer,
                                            d::KillSwitchEpoch{0}),
          "create: latch epoch zero refused");
    auto c = ks::KillSwitchController::create(journal, port, sink, clock, ks_producer,
                                              d::KillSwitchEpoch{41});
    check(c.has_value(), "create: valid producer and epoch accepted");
    check(!c->is_active() && !c->activated_at() && !c->cause() && !c->source(),
          "create: latch starts clear");
    check(c->epoch() == d::KillSwitchEpoch{41} && !c->epoch_exhausted() &&
              c->in_flight_count() == 0u,
          "create: latch epoch is the seed; nothing in flight");
    check(c->recovery_input(operator_id) == d::TradingInput::recovery(operator_id, true, at(0)),
          "create: recovery input says the cause is cleared while the latch is clear");
    check(journal.head().record_count == 0u && sink.records().empty() && port.cancels().empty(),
          "create: nothing journaled, sunk, or sent");
}

void test_activation_matrix()
{
    // Every reachable state x every cause x every source: the latch is set,
    // the state fails closed (HALTED, or DISABLED for the disabling causes and
    // from the start-up states and REPLAY), never an operating mode, and three
    // records are journaled.
    for (const State s : d::all_reachable_trading_states) {
        for (const Cause cause : d::all_fail_closed_causes) {
            for (int src = 0; src < ks::activation_source_count; ++src) {
                const Src source = static_cast<Src>(src);
                if (source != Src::FAIL_CLOSED_TRIGGER && cause != Cause::KILL_SWITCH) {
                    continue;  // Operator and loss activations use KILL_SWITCH.
                }
                Unit u;
                auto m = machine_in(s);
                check(m.reachable_state() == s, "matrix: fixture state");
                const G before = m.state();
                ks::ActivationReport rep =
                    source == Src::OPERATOR_COMMAND
                        ? u.ctl->activate_by_operator(operator_id, "drill", m)
                    : source == Src::LOSS_LIMIT_BREACH ? u.ctl->activate_on_loss_breach(m)
                                                       : u.ctl->activate_on_trigger(cause, m);
                const bool to_disabled = d::disables(cause) || s == State::BOOT ||
                                         s == State::SELF_TEST || s == State::DATA_WARMUP ||
                                         s == State::REPLAY || s == State::DISABLED;
                const G expected = to_disabled ? G::DISABLED : G::HALTED;
                const std::string l = "matrix " + std::string{d::to_string(to_global(s))} + " " +
                                      std::string{d::to_string(cause)} + " " +
                                      std::string{ks::to_string(source)};
                check(u.ctl->is_active() && rep.newly_activated, l + ": latch set");
                check(m.state() == expected && rep.transition.to == expected,
                      l + ": state " + std::string{d::to_string(m.state())});
                check(m.state() != G::PAPER && m.state() != G::SHADOW &&
                          m.state() != G::RECONCILING,
                      l + ": never an operating mode");
                check(rep.source == source && rep.cause == cause && rep.at == at(0),
                      l + ": report source, cause, time");
                check(rep.records_journaled == 3u && rep.records_to_secondary == 0u &&
                          !rep.journal_failure && !rep.internal_failure,
                      l + ": three records journaled");
                expect_activation_records(ks_records_of(u.journal), 0, source, cause, before,
                                          expected, l);
                check(u.port.submits() == 0u, l + ": nothing sent");
            }
        }
    }
}

void test_undefined_cause_and_operator_inputs()
{
    // An undefined cause is applied as KILL_SWITCH; never refused.
    {
        Unit u;
        auto m = machine_in(State::PAPER);
        const auto rep = u.ctl->activate_on_trigger(static_cast<Cause>(200), m);
        check(u.ctl->is_active() && rep.cause == Cause::KILL_SWITCH && m.state() == G::HALTED,
              "undefined cause: applied as KILL_SWITCH, HALTED");
        check(rep.transition.outcome == d::TradingTransitionOutcome::APPLIED,
              "undefined cause: the trigger is a well-formed input");
    }
    // An operator command with operator zero still halts; the operator is
    // recorded as absent.
    {
        Unit u;
        auto m = machine_in(State::SHADOW);
        const auto rep = u.ctl->activate_by_operator(d::OperatorId{0}, "zero operator", m);
        check(u.ctl->is_active() && m.state() == G::HALTED, "operator zero: still halts");
        check(!rep.operator_recorded && !rep.reason_truncated, "operator zero: reported");
        const auto recs = ks_records_of(u.journal);
        const auto act =
            recs.empty() ? std::nullopt : ks::decode_kill_switch_record(recs[0].payload);
        check(act && !act->operator_id && act->reason == "zero operator",
              "operator zero: recorded as absent, reason kept");
    }
    // A reason longer than 255 bytes is cut, not refused.
    {
        Unit u;
        auto m = machine_in(State::PAPER);
        const std::string long_reason(300, 'r');
        const auto rep = u.ctl->activate_by_operator(operator_id, long_reason, m);
        check(u.ctl->is_active() && rep.operator_recorded && rep.reason_truncated,
              "long reason: halts, reported cut");
        const auto recs = ks_records_of(u.journal);
        const auto act =
            recs.empty() ? std::nullopt : ks::decode_kill_switch_record(recs[0].payload);
        check(act && act->operator_id == operator_id && act->reason.size() == ks::max_reason_bytes,
              "long reason: recorded with 255 bytes");
        check(rep.records_journaled == 3u, "long reason: all records journaled");
    }
}

void test_working_orders_and_cancels()
{
    Unit u;
    auto m = machine_in(State::PAPER);
    expect_ks_error(u.ctl->register_working_order(d::OrderId{0}), KE::INVALID_ORDER,
                    "register: zero ID");
    expect_ks_ok(u.ctl->register_working_order(d::OrderId{11}), "register 11");
    expect_ks_ok(u.ctl->register_working_order(d::OrderId{12}), "register 12");
    expect_ks_ok(u.ctl->register_working_order(d::OrderId{13}), "register 13");
    expect_ks_error(u.ctl->register_working_order(d::OrderId{12}), KE::DUPLICATE_ORDER,
                    "register: duplicate");
    expect_ks_ok(u.ctl->order_terminal(d::OrderId{13}), "terminal 13");
    expect_ks_error(u.ctl->order_terminal(d::OrderId{13}), KE::UNKNOWN_ORDER,
                    "terminal: not registered");
    check(u.ctl->working_order_count() == 2u, "two working orders");

    // While clear, request_cancels() sends nothing.
    const auto idle = u.ctl->request_cancels();
    check(idle.sent == 0u && u.port.cancels().empty(), "request_cancels while clear: nothing sent");

    // Activation: a cancel for each working order, after the activation and
    // transition records are journaled (journal first).
    const auto rep = u.ctl->activate_on_trigger(Cause::EXECUTION_DISCONNECT, m);
    check(rep.cancels.working_orders == 2u && rep.cancels.sent == 2u &&
              rep.cancels.failures.empty() && !rep.cancels.lists_truncated,
          "activation: two cancels sent");
    check(u.port.cancels() == std::vector<d::OrderId>{d::OrderId{11}, d::OrderId{12}} &&
              rep.cancels.sent_orders == u.port.cancels(),
          "activation: cancels for orders 11 and 12, reported");
    check(u.port.records_at_cancel() == std::vector<std::uint64_t>{2u, 2u},
          "activation: activation and transition journaled before the first cancel");
    check(u.port.submits() == 0u, "activation: no order sent");
    const auto recs = ks_records_of(u.journal);
    const auto alert =
        recs.size() < 3 ? std::nullopt : ks::decode_kill_switch_record(recs[2].payload);
    check(alert && alert->working_orders == 2u && alert->cancels_sent == 2u &&
              alert->cancels_failed == 0u,
          "activation: alert carries the cancel results");

    // No registration while the latch is set.
    expect_ks_error(u.ctl->register_working_order(d::OrderId{14}), KE::KILL_SWITCH_ACTIVE,
                    "register while active");

    // A second activation sets nothing new and sends no duplicate cancel.
    const auto again = u.ctl->activate_on_trigger(Cause::TIME_UNRELIABLE, m);
    check(!again.newly_activated && u.ctl->cause() == Cause::EXECUTION_DISCONNECT,
          "second activation: latch keeps the first cause");
    check(again.cancels.sent == 0u && u.port.cancels().size() == 2u,
          "second activation: no duplicate cancel");
    check(m.state() == G::HALTED &&
              again.transition.outcome == d::TradingTransitionOutcome::INVALID,
          "second activation: trigger in HALTED fails closed, stays HALTED");
    check(again.records_journaled == 3u, "second activation: still journaled");
    check(u.ctl->request_cancels().sent == 0u, "request_cancels: nothing left to send");

    // A rejected cancel of an order the venue still holds (TPLAT-080): its
    // cancel counts as not sent, and request_cancels() sends it again.
    expect_ks_error(u.ctl->cancel_rejected(d::OrderId{13}), KE::UNKNOWN_ORDER,
                    "cancel rejected: not registered");
    expect_ks_ok(u.ctl->cancel_rejected(d::OrderId{11}), "cancel rejected: order 11");
    check(u.ctl->cancels_sent_count() == 1u && u.ctl->working_order_count() == 2u,
          "cancel rejected: order 11's cancel counts as not sent; still working");
    const auto resent = u.ctl->request_cancels();
    check(resent.sent == 1u && resent.sent_orders == std::vector<d::OrderId>{d::OrderId{11}} &&
              u.port.cancels().size() == 3u && u.ctl->cancels_sent_count() == 2u,
          "cancel rejected: request_cancels() sends it again, once");

    // Failed cancels are reported and retried by request_cancels().
    Unit v;
    auto m2 = machine_in(State::PAPER);
    expect_ks_ok(v.ctl->register_working_order(d::OrderId{21}), "register 21");
    v.port.fail_with(E::VENUE_UNREACHABLE);
    const auto failed = v.ctl->activate_on_trigger(Cause::EXECUTION_DISCONNECT, m2);
    check(failed.cancels.sent == 0u && failed.cancels.failures.size() == 1u &&
              failed.cancels.failures[0] == ks::CancelFailure{d::OrderId{21}, E::VENUE_UNREACHABLE},
          "failed cancel: reported with the port error");
    check(v.ctl->cancels_sent_count() == 0u, "failed cancel: not counted as sent");
    expect_ks_ok(v.ctl->cancel_rejected(d::OrderId{21}), "failed cancel: cancel_rejected accepted");
    check(v.ctl->cancels_sent_count() == 0u && v.ctl->working_order_count() == 1u,
          "failed cancel: cancel_rejected changes nothing without a sent cancel");
    const auto v_recs = ks_records_of(v.journal);
    const auto v_alert =
        v_recs.size() < 3 ? std::nullopt : ks::decode_kill_switch_record(v_recs[2].payload);
    check(v_alert && v_alert->cancels_failed == 1u && v_alert->cancels_sent == 0u,
          "failed cancel: alert records the failure");
    v.port.fail_with(std::nullopt);
    const auto retry = v.ctl->request_cancels();
    check(retry.sent == 1u && retry.failures.empty() && v.port.cancels().size() == 2u &&
              v.ctl->cancels_sent_count() == 1u,
          "failed cancel: retried and sent");
}

void test_reset_rules()
{
    Unit u;
    auto m = machine_in(State::PAPER);
    const auto auth = authority();
    check(auth.has_value() && auth->operator_id() == operator_id,
          "console: authority for a valid operator");
    check(!authority(d::OperatorId{0}).has_value(), "console: no authority for operator zero");

    expect_ks_error(u.ctl->reset(*auth, "nothing to reset", m), KE::NOT_ACTIVE,
                    "reset while clear");
    (void)u.ctl->activate_by_operator(operator_id, "drill", m);
    const std::uint64_t records_before = u.journal.head().record_count;
    expect_ks_error(u.ctl->reset(ks::OperatorConsole::unchecked(d::OperatorId{0}), "forged", m),
                    KE::INVALID_OPERATOR, "reset: forged authority for operator zero");
    expect_ks_error(u.ctl->reset(*auth, "", m), KE::INVALID_REASON, "reset: empty reason");
    expect_ks_error(u.ctl->reset(*auth, std::string(256, 'x'), m), KE::INVALID_REASON,
                    "reset: reason too long");
    check(u.ctl->is_active() && u.journal.head().record_count == records_before,
          "refused resets: latch set, nothing journaled");

    // Journal failure: the latch stays set and the reset goes to the sink.
    u.journal.fail_next_append(a::MemoryFault::WRITE_FAILED);
    expect_ks_error(u.ctl->reset(*auth, "operator reset", m), KE::JOURNAL_UNAVAILABLE,
                    "reset: journal failure");
    check(u.ctl->is_active(), "reset journal failure: latch still set");
    check(u.sink.records().size() == 1u && u.sink.records()[0].type == AT::OPERATOR_ACTION &&
              u.sink.records()[0].record && u.sink.records()[0].record->action == Act::RESET &&
              u.sink.records()[0].failure.error == a::JournalError::WRITE_FAILED,
          "reset journal failure: reset record in the secondary sink");
    check(m.state() == G::HALTED, "reset journal failure: state unchanged");
}

void test_reset_success()
{
    Unit u;
    auto m = machine_in(State::PAPER);
    expect_ks_ok(u.ctl->register_working_order(d::OrderId{41}), "register 41");
    (void)u.ctl->activate_on_trigger(Cause::RECONCILIATION_MISMATCH, m);
    u.clock.set_time(at(5 * ms));
    const auto auth = authority();
    expect_ks_ok(u.ctl->reset(*auth, "root cause recorded in incident note", m), "reset");
    check(!u.ctl->is_active() && !u.ctl->cause() && !u.ctl->activated_at() && !u.ctl->source(),
          "reset: latch clear");
    check(m.state() == G::HALTED, "reset: trading state stays HALTED");
    const auto recs = ks_records_of(u.journal);
    check(recs.size() == 4u && recs[3].type == AT::OPERATOR_ACTION,
          "reset: OPERATOR_ACTION record");
    const auto rec =
        recs.size() < 4 ? std::nullopt : ks::decode_kill_switch_record(recs[3].payload);
    check(rec && rec->action == Act::RESET && rec->operator_id == operator_id &&
              rec->cause == Cause::RECONCILIATION_MISMATCH && rec->at == at(5 * ms) &&
              rec->state_before == G::HALTED && rec->state_after == G::HALTED &&
              rec->reason == "root cause recorded in incident note" && rec->working_orders == 1u &&
              rec->cancels_sent == 1u,
          "reset: record contents (operator, time, reason, cause)");
    check(u.ctl->recovery_input(operator_id) ==
              d::TradingInput::recovery(operator_id, true, at(5 * ms)),
          "reset: recovery input says the cause is cleared");
    expect_ks_error(u.ctl->reset(*auth, "again", m), KE::NOT_ACTIVE, "reset: second reset refused");
    // The order whose cancel was sent is still working; a new activation does
    // not cancel it twice.
    (void)u.ctl->activate_on_trigger(Cause::KILL_SWITCH, m);
    check(u.port.cancels().size() == 1u, "reactivation: no duplicate cancel");
}

// ---------------------------------------------------------------------------
// Encodings
// ---------------------------------------------------------------------------

void test_record_encoding()
{
    const ks::KillSwitchRecord full{Act::RESET,
                                    Src::OPERATOR_COMMAND,
                                    Cause::TIME_UNRELIABLE,
                                    operator_id,
                                    at(123),
                                    G::HALTED,
                                    G::HALTED,
                                    7u,
                                    5u,
                                    2u,
                                    "reason text"};
    const auto bytes = ks::encode_kill_switch_record(full);
    check(bytes.has_value() && bytes->size() == 36u + full.reason.size(), "record: encoded size");
    check(bytes && ks::decode_kill_switch_record(*bytes) == full, "record: round trip");

    // Oracle for the fixed layout.
    std::vector<std::uint8_t> oracle{1, 2, 0, 3, 1, 31, 0, 0, 0, 0, 0, 0, 0};
    const auto t = static_cast<std::uint64_t>(base_time + 123);
    for (int i = 0; i < 8; ++i) {
        oracle.push_back(static_cast<std::uint8_t>(t >> (8 * i)));
    }
    for (const std::uint8_t b :
         {std::uint8_t{8}, std::uint8_t{8}, std::uint8_t{7}, std::uint8_t{0}, std::uint8_t{0},
          std::uint8_t{0}, std::uint8_t{5}, std::uint8_t{0}, std::uint8_t{0}, std::uint8_t{0},
          std::uint8_t{2}, std::uint8_t{0}, std::uint8_t{0}, std::uint8_t{0}, std::uint8_t{11}}) {
        oracle.push_back(b);
    }
    for (const char c : std::string_view{"reason text"}) {
        oracle.push_back(static_cast<std::uint8_t>(c));
    }
    check(bytes && *bytes == oracle, "record: bytes equal the documented layout");

    ks::KillSwitchRecord bare = full;
    bare.operator_id.reset();
    bare.reason.clear();
    bare.action = Act::ACTIVATED;
    bare.source = Src::LOSS_LIMIT_BREACH;
    const auto bare_bytes = ks::encode_kill_switch_record(bare);
    check(bare_bytes && ks::decode_kill_switch_record(*bare_bytes) == bare,
          "record: round trip without operator and reason");

    // Encoder refusals.
    ks::KillSwitchRecord bad = full;
    bad.operator_id = d::OperatorId{0};
    check(!ks::encode_kill_switch_record(bad), "record: present zero operator refused");
    bad = full;
    bad.reason = std::string(256, 'x');
    check(!ks::encode_kill_switch_record(bad), "record: reason over 255 refused");
    bad = full;
    bad.cause = static_cast<Cause>(10);
    check(!ks::encode_kill_switch_record(bad), "record: undefined cause refused");
    bad = full;
    bad.state_after = static_cast<G>(11);
    check(!ks::encode_kill_switch_record(bad), "record: undefined state refused");
    bad = full;
    bad.action = static_cast<Act>(3);
    check(!ks::encode_kill_switch_record(bad), "record: undefined action refused");
    bad = full;
    bad.source = static_cast<Src>(3);
    check(!ks::encode_kill_switch_record(bad), "record: undefined source refused");

    // Decoder refusals: every truncation, a trailing byte, and each field
    // corrupted.
    if (bytes) {
        for (std::size_t n = 0; n < bytes->size(); ++n) {
            check(!ks::decode_kill_switch_record(std::span{bytes->data(), n}),
                  "record: truncation to " + std::to_string(n) + " bytes refused");
        }
        auto longer = *bytes;
        longer.push_back(0);
        check(!ks::decode_kill_switch_record(longer), "record: trailing byte refused");
        const auto corrupt = [&](std::size_t offset, std::uint8_t value, std::string_view what) {
            auto b = *bytes;
            b[offset] = value;
            check(!ks::decode_kill_switch_record(b), "record: " + std::string{what} + " refused");
        };
        corrupt(0, 2, "format version 2");
        corrupt(1, 3, "undefined action");
        corrupt(2, 3, "undefined source");
        corrupt(3, 10, "undefined cause");
        corrupt(4, 2, "operator flag 2");
        corrupt(21, 11, "undefined state before");
        corrupt(22, 11, "undefined state after");
        auto zero_op = *bytes;
        zero_op[5] = 0;
        check(!ks::decode_kill_switch_record(zero_op), "record: present zero operator refused");
    }
    if (bare_bytes) {
        auto ghost = *bare_bytes;
        ghost[5] = 1;
        check(!ks::decode_kill_switch_record(ghost), "record: operator value behind absent flag");
    }
}

void test_transition_encoding()
{
    // Transitions as the state machine produces them, including invalid and
    // malformed inputs (a present zero operator is kept as applied).
    std::vector<d::TradingTransition> samples;
    {
        auto m = machine_in(State::PAPER);
        samples.push_back(m.apply(d::TradingInput::trigger(Cause::KILL_SWITCH, at(1))));
        samples.push_back(m.apply(d::TradingInput::recovery(operator_id, false, at(2))));
        samples.push_back(m.apply(d::TradingInput::recovery(d::OperatorId{0}, true, at(3))));
        samples.push_back(m.apply(d::TradingInput::recovery(operator_id, true, at(4))));
        samples.push_back(
            m.apply(d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id, G::LIVE, at(5))));
        auto dis = machine_in(State::DISABLED);
        samples.push_back(dis.apply(
            d::TradingInput::operator_action(TrE::OPERATOR_SHUTDOWN, operator_id, at(6))));
    }
    check(samples[1].invalid_reason == d::TradingInvalidReason::CAUSE_NOT_CLEARED &&
              samples[2].invalid_reason == d::TradingInvalidReason::MALFORMED_INPUT &&
              samples[4].invalid_reason == d::TradingInvalidReason::FUTURE_MODE_NOT_AUTHORIZED &&
              samples[5].exit_requested,
          "transition samples cover invalid, malformed, future-mode, and exit records");
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const auto bytes = ks::encode_trading_transition(samples[i]);
        check(bytes && bytes->size() == ks::trading_transition_payload_bytes,
              "transition " + std::to_string(i) + ": encoded size");
        check(bytes && ks::decode_trading_transition(*bytes) == samples[i],
              "transition " + std::to_string(i) + ": round trip");
    }
    const auto bytes = ks::encode_trading_transition(samples[0]);
    if (bytes) {
        std::vector<std::uint8_t> oracle{1, 4, 8, 10};
        const auto t = static_cast<std::uint64_t>(base_time + 1);
        for (int i = 0; i < 8; ++i) {
            oracle.push_back(static_cast<std::uint8_t>(t >> (8 * i)));
        }
        constexpr std::array<std::uint8_t, 18> tail{0, 0, 0, 0, 0, 0, 0, 0, 0,
                                                    0, 0, 1, 8, 0, 0, 0, 0, 0};
        oracle.insert(oracle.end(), tail.begin(), tail.end());
        check(*bytes == oracle, "transition: bytes equal the documented layout");
        for (std::size_t n = 0; n < bytes->size(); ++n) {
            check(!ks::decode_trading_transition(std::span{bytes->data(), n}),
                  "transition: truncation to " + std::to_string(n) + " bytes refused");
        }
        auto longer = *bytes;
        longer.push_back(0);
        check(!ks::decode_trading_transition(longer), "transition: trailing byte refused");
        const auto corrupt = [&](std::size_t offset, std::uint8_t value, std::string_view what) {
            auto b = *bytes;
            b[offset] = value;
            check(!ks::decode_trading_transition(b),
                  "transition: " + std::string{what} + " refused");
        };
        corrupt(0, 2, "format version 2");
        corrupt(1, 11, "undefined from");
        corrupt(2, 11, "undefined to");
        corrupt(3, 17, "undefined event");
        corrupt(12, 2, "operator flag 2");
        corrupt(13, 1, "operator value behind absent flag");
        corrupt(22, 1, "mode value behind absent flag");
        corrupt(24, 10, "undefined cause");
        corrupt(25, 2, "cause-cleared flag 2");
        corrupt(26, 2, "undefined outcome");
        corrupt(28, 1, "reason value behind absent flag");
        corrupt(29, 2, "exit flag 2");
    }
    d::TradingTransition bad = samples[0];
    bad.input.cause = static_cast<Cause>(10);
    check(!ks::encode_trading_transition(bad), "transition: undefined cause refused");
}

// ---------------------------------------------------------------------------
// INV-13 property: no approval after activation
// ---------------------------------------------------------------------------

// SplitMix64 (fixed seed; no <random>).
struct SplitMix64 {
    std::uint64_t state;
    std::uint64_t next()
    {
        std::uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    std::uint64_t below(std::uint64_t n) { return next() % n; }
};

void test_inv13_property()
{
    SplitMix64 rng{0x5EED00407A110001ull};
    int approvals_before = 0;
    int evaluations_after = 0;
    for (int run = 0; run < 150; ++run) {
        World w;
        const int n = 4 + static_cast<int>(rng.below(20));
        const int k = 1 + static_cast<int>(rng.below(static_cast<std::uint64_t>(n - 1)));
        std::int64_t now = 0;
        std::uint64_t intent = 1;
        bool active = false;
        std::int64_t activated = 0;
        for (int i = 0; i < n; ++i) {
            // Steps of 0..9 ms: activation and evaluation sometimes share a
            // timestamp.
            now += static_cast<std::int64_t>(rng.below(10)) * ms;
            w.set_time(now);
            if (i == k) {
                const auto pick = rng.below(3);
                const Cause cause = d::all_fail_closed_causes[rng.below(10)];
                (void)(pick == 0
                           ? w.kill().activate_by_operator(operator_id, "property", w.trading())
                       : pick == 1 ? w.kill().activate_on_loss_breach(w.trading())
                                   : w.kill().activate_on_trigger(cause, w.trading()));
                active = true;
                activated = now;
            }
            const bool force_paper = rng.below(2) == 0;
            const auto res = w.evaluate(intent++, force_paper ? Conditions{.state = State::PAPER}
                                                              : Conditions{});
            if (!active) {
                approvals_before += res.status == r::EvaluationStatus::APPROVED ? 1 : 0;
                continue;
            }
            ++evaluations_after;
            const std::string l = "INV-13 run " + std::to_string(run) + " eval " +
                                  std::to_string(i) + " (activated at +" +
                                  std::to_string(activated) + " ns, now +" + std::to_string(now) +
                                  " ns)";
            check(blocked(res) && res.decision &&
                      res.decision->type() == d::RiskDecisionType::REJECTED,
                  l + ": no approval after activation");
            check(has_code(res, Code::RMS_KILL_SWITCH), l + ": RMS_KILL_SWITCH recorded");
        }
    }
    check(approvals_before > 0, "INV-13: approvals happen before activation (not vacuous)");
    check(evaluations_after > 0, "INV-13: evaluations after activation exist");
}

// ---------------------------------------------------------------------------
// Runbook section 2 scenarios
// ---------------------------------------------------------------------------

// Scenario 1: operator kill command.
void scenario_operator_command()
{
    World w;
    const auto id = w.order(1);
    w.set_time(2 * ms);
    (void)w.step();
    check(id && w.machine(*id).state() == S::ACKNOWLEDGED, "s1: order working");
    const std::size_t before = ks_records_of(w.journal()).size();
    const std::uint64_t submits = w.port().submits();
    const auto rep = w.kill().activate_by_operator(operator_id, "operator drill", w.trading());
    w.cancels_sent(rep.cancels);
    expect_halted(w, rep, Cause::KILL_SWITCH, G::HALTED, submits, 100, "s1 operator command");
    check(rep.source == Src::OPERATOR_COMMAND && rep.operator_recorded, "s1: operator source");
    expect_activation_records(ks_records_of(w.journal()), before, Src::OPERATOR_COMMAND,
                              Cause::KILL_SWITCH, G::PAPER, G::HALTED, "s1");
    check(rep.cancels.sent == 1u && w.port().cancels() == 1u, "s1: cancel sent for the order");
    w.set_time(4 * ms);
    (void)w.step();
    check(id && w.machine(*id).state() == S::CANCELLED, "s1: order cancelled by the venue");
    check(w.kill().working_order_count() == 0u, "s1: no working order left");
    check(w.port().submits() == submits, "s1: no order, flattening, or hedge sent");
    g_runbook_rows_covered.insert("Operator kill command");
}

// Scenario 2: stale or missing market data.
void scenario_stale_data()
{
    World w;
    const auto stale = w.evaluate(1, Conditions{.market_age = 2 * sec});
    check(blocked(stale) && has_code(stale, Code::RMS_MARKET_STALE) && !stale.fail_closed,
          "s2: RMS rejects stale data (RMS_MARKET_STALE)");
    const std::uint64_t submits = w.port().submits();
    const auto rep = w.kill().activate_on_trigger(Cause::MARKET_DATA_INVALID, w.trading());
    expect_halted(w, rep, Cause::MARKET_DATA_INVALID, G::HALTED, submits, 10, "s2 stale data");
    const auto after = w.evaluate(20, Conditions{.market_age = 2 * sec, .state = State::PAPER});
    check(blocked(after) && has_code(after, Code::RMS_KILL_SWITCH) &&
              has_code(after, Code::RMS_MARKET_STALE),
          "s2: both RMS_KILL_SWITCH and RMS_MARKET_STALE recorded");
    g_runbook_rows_covered.insert("Stale / missing data");
}

// Scenario 3: execution disconnect.
void scenario_execution_disconnect()
{
    World w;
    const auto id = w.order(1);
    w.set_time(2 * ms);
    (void)w.step();
    w.drop_connection();
    check(id && w.machine(*id).state() == S::RECONCILIATION_REQUIRED,
          "s3: order to RECONCILIATION_REQUIRED on disconnect");
    const std::uint64_t submits = w.port().submits();
    const auto rep = w.kill().activate_on_trigger(Cause::EXECUTION_DISCONNECT, w.trading());
    expect_halted(w, rep, Cause::EXECUTION_DISCONNECT, G::HALTED, submits, 10,
                  "s3 execution disconnect");
    check(w.port().cancels() == 1u && rep.cancels.sent == 0u && rep.cancels.failures.size() == 1u &&
              rep.cancels.failures[0].error == E::VENUE_UNREACHABLE,
          "s3: cancel requested through the port; refused while down");
    expect_accepted(w.matcher().reconnect(), "s3: reconnect");
    w.set_time(3 * ms);
    const auto retry = w.kill().request_cancels();
    check(retry.sent == 1u && w.port().cancels() == 2u, "s3: cancel sent after reconnect");
    w.set_time(5 * ms);
    (void)w.step();
    const bool confirmed =
        std::any_of(w.delivered().begin(), w.delivered().end(), [&](const d::OrderEvent& e) {
            return id && e.client_order_id().value() == *id && e.type() == T::CANCEL_CONFIRMED;
        });
    check(confirmed, "s3: venue confirms the cancel");
    check(w.port().submits() == submits, "s3: no order sent");
    g_runbook_rows_covered.insert("Broker / execution disconnect");
}

// Scenario 4: disk or audit failure, including persistent failure.
void scenario_audit_failure()
{
    {
        World w;
        const auto id = w.order(1);
        check(id.has_value(), "s4: order working before the failure");
        w.journal().fail_next_append(a::MemoryFault::WRITE_FAILED);
        const auto res = w.evaluate(2);
        check(res.status == r::EvaluationStatus::AUDIT_UNAVAILABLE && !res.request &&
                  res.fail_closed == Cause::JOURNAL_WRITE_FAILURE,
              "s4: RMS reports AUDIT_UNAVAILABLE and the trigger");
        const std::uint64_t submits = w.port().submits();
        const auto rep = w.kill().activate_on_trigger(*res.fail_closed, w.trading());
        check(w.kill().is_active() && w.trading().state() == G::HALTED,
              "s4: halts although the journal is down");
        check(rep.records_journaled == 0u && rep.records_to_secondary == 3u &&
                  rep.journal_failure &&
                  rep.journal_failure->error == a::JournalError::JOURNAL_HALTED,
              "s4: every record went to the secondary sink");
        const auto& sunk = w.sink().records();
        check(sunk.size() == 3u && sunk[0].type == AT::ALERT && sunk[0].record &&
                  sunk[0].record->action == Act::ACTIVATED &&
                  sunk[1].type == AT::TRADING_STATE_TRANSITION && sunk[1].transition &&
                  sunk[1].transition->to == G::HALTED && sunk[2].type == AT::ALERT &&
                  sunk[2].record && sunk[2].record->action == Act::CANCEL_SUMMARY,
              "s4: sink holds activation, transition, and alert");
        check(rep.cancels.sent == 1u, "s4: cancels still sent");
        check(w.port().submits() == submits, "s4: nothing sent");
        const auto probe = w.evaluate(3, Conditions{.state = State::PAPER});
        check(blocked(probe), "s4: new intent rejected");
        // The reset cannot be recorded: the latch stays set.
        const auto auth = authority();
        expect_ks_error(w.kill().reset(*auth, "try reset", w.trading()), KE::JOURNAL_UNAVAILABLE,
                        "s4: reset refused while the journal is down");
        check(w.kill().is_active() && w.sink().records().size() == 4u,
              "s4: latch set; refused reset in the sink");
        g_causes_covered.insert(Cause::JOURNAL_WRITE_FAILURE);
    }
    {
        World w;
        const std::uint64_t submits = w.port().submits();
        const auto rep =
            w.kill().activate_on_trigger(Cause::JOURNAL_WRITE_FAILURE_PERSISTENT, w.trading());
        expect_halted(w, rep, Cause::JOURNAL_WRITE_FAILURE_PERSISTENT, G::DISABLED, submits, 10,
                      "s4 persistent journal failure");
        g_runbook_rows_covered.insert("Persistent journal failure");
    }
    g_runbook_rows_covered.insert("Disk / audit failure");
}

// Scenario 5: clock unreliable.
void scenario_time_error()
{
    World w;
    auto monitor = d::TimeReliabilityMonitor::create(d::Duration{sec});
    check(monitor.has_value(), "s5: monitor created");
    (void)monitor->observe(at(10 * ms));
    const d::TimeHealth health = monitor->observe(at(9 * ms));
    check(health == d::TimeHealth::BACKWARD_JUMP, "s5: backward jump detected");
    const auto res = w.evaluate(1, Conditions{.time_health = health});
    check(blocked(res) && has_code(res, Code::RMS_TIME_UNRELIABLE) &&
              res.fail_closed == Cause::TIME_UNRELIABLE,
          "s5: RMS rejects with RMS_TIME_UNRELIABLE and the trigger");
    const std::uint64_t submits = w.port().submits();
    const auto rep = w.kill().activate_on_trigger(*res.fail_closed, w.trading());
    expect_halted(w, rep, Cause::TIME_UNRELIABLE, G::HALTED, submits, 10, "s5 time error");
    g_runbook_rows_covered.insert("Time error");
}

// Scenario 5b (TPLAT-067): an activation after a backward clock step. The
// kill switch journals at its own clock reading; the journal stores each of
// its records at the previous record's time, after a CLOCK_REGRESSION record,
// so record times never decrease and the jump stays visible.
void scenario_backward_clock_activation()
{
    World w;
    w.set_time(10 * ms);
    const auto before = w.evaluate(1);
    check(before.journaled, "s5b: RMS journals at 10 ms");
    const std::size_t first = static_cast<std::size_t>(w.journal().head().record_count);
    w.set_time(9 * ms);  // One millisecond back.
    const std::uint64_t submits = w.port().submits();
    const auto rep = w.kill().activate_on_trigger(Cause::TIME_UNRELIABLE, w.trading());
    check(rep.at == at(9 * ms), "s5b: the activation keeps its clock reading");
    expect_halted(w, rep, Cause::TIME_UNRELIABLE, G::HALTED, submits, 20, "s5b backward step");
    const auto recs = w.journal().read_all();
    check(recs.has_value(), "s5b: the journal verifies");
    if (!recs.has_value()) {
        return;
    }
    const auto order = a::check_time_order(recs.value());
    check(order.has_value() && order.value().backward_steps == 0u &&
              order.value().clock_regressions >= 3u,
          "s5b: no record goes backward; the jump is evidenced");
    std::size_t ks_records = 0;
    bool evidenced = true;
    for (std::size_t i = first; i < recs.value().size(); ++i) {
        const a::JournalRecord& rec = recs.value()[i];
        if (!(rec.producer == ks_producer) || rec.type == AT::CLOCK_REGRESSION) {
            continue;
        }
        ++ks_records;
        const a::JournalRecord& prev = recs.value()[i - 1u];
        const auto ev = a::decode_clock_regression(prev.payload);
        evidenced = evidenced && rec.timestamp == at(10 * ms) &&
                    prev.type == AT::CLOCK_REGRESSION && prev.producer == ks_producer &&
                    ev.has_value() && ev.value().observed == at(9 * ms) &&
                    ev.value().entry_type == rec.type;
    }
    check(ks_records >= 3u && evidenced,
          "s5b: each kill-switch record is at 10 ms after evidence of the 9 ms reading");
}

// Scenario 6: config invalid -> DISABLED, not HALTED.
void scenario_config_mismatch()
{
    r::RiskConfig tampered = risk_config();
    tampered.max_order_quantity = d::Quantity{999};  // After the checksum.
    World w{tampered};
    check(w.rms().config_error() == r::ConfigError::CHECKSUM_MISMATCH,
          "s6: RMS refuses the tampered config");
    const auto res = w.evaluate(1);
    check(blocked(res) && has_code(res, Code::RMS_CONFIG_INVALID) &&
              res.fail_closed == Cause::CONFIG_MISMATCH,
          "s6: RMS_CONFIG_INVALID with the CONFIG_MISMATCH trigger");
    const std::uint64_t submits = w.port().submits();
    const auto rep = w.kill().activate_on_trigger(*res.fail_closed, w.trading());
    expect_halted(w, rep, Cause::CONFIG_MISMATCH, G::DISABLED, submits, 10, "s6 config mismatch");
    check(w.trading().state() != G::HALTED, "s6: DISABLED, not HALTED");
    // DISABLED is left only by restart: even after the latch is reset, the
    // recovery input is not in the table and the machine stays DISABLED.
    const auto auth = authority();
    expect_ks_ok(w.kill().reset(*auth, "approved config reloaded", w.trading()), "s6: reset");
    const auto rec = w.trading().apply(w.kill().recovery_input(operator_id));
    check(rec.outcome == d::TradingTransitionOutcome::INVALID &&
              rec.invalid_reason == d::TradingInvalidReason::NOT_IN_TABLE &&
              w.trading().state() == G::DISABLED,
          "s6: no recovery from DISABLED; restart required");
    const auto restarted = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0));
    check(restarted.state() == G::BOOT, "s6: restart -> BOOT");
    g_runbook_rows_covered.insert("Config mismatch");
}

d::PositionSnapshot pos(std::int64_t net, d::PositionSource source, d::Timestamp as_of)
{
    return d::PositionSnapshot::create(header(3, as_of), inst_a, source, d::Quantity{net}, 0u,
                                       no_money(), no_money(), as_of)
        .value();
}

// Scenarios 7 and 8: reconciliation mismatch (an external manual order) and
// position mismatch, through the real reconciliation engine.
void scenario_reconciliation(bool manual_order)
{
    World w;
    auto engine = rc::ReconciliationEngine::create(w.clock(), recon_identity, recon_policy);
    check(engine.has_value(), "s7/8: engine created");
    const d::Timestamp now = w.clock().peek();
    rc::StateView internal{platform_source, now, {}, {}};
    rc::StateView external{venue_source, now, {}, {}};
    if (manual_order) {
        external.orders.push_back(rc::OrderRecord{d::OrderId{777}, inst_a, d::Side::BUY,
                                                  d::Quantity{5}, S::ACKNOWLEDGED, d::Quantity{0}});
    } else {
        internal.positions.push_back(pos(10, d::PositionSource::INTERNAL, now));
        external.positions.push_back(pos(0, d::PositionSource::EXTERNAL, now));
    }
    const auto outcome = engine->reconcile(internal, external);
    const d::DiscrepancyKind kind = manual_order ? d::DiscrepancyKind::ORDER_MISSING_INTERNALLY
                                                 : d::DiscrepancyKind::POSITION_MISMATCH;
    check(outcome.has_value() && outcome.result().status() == d::ReconciliationStatus::MISMATCH &&
              outcome.result().discrepancy_count() == 1u &&
              outcome.result().details()[0].kind == kind,
          manual_order ? "s7: manual order is ORDER_MISSING_INTERNALLY" : "s8: POSITION_MISMATCH");
    const auto input = rc::trading_input_for(outcome, w.trading().reachable_state(), now);
    check(input && input->event == TrE::FAIL_CLOSED_TRIGGER &&
              input->cause == Cause::RECONCILIATION_MISMATCH,
          "s7/8: the engine asks for the RECONCILIATION_MISMATCH trigger");
    const std::uint64_t submits = w.port().submits();
    const auto rep = w.kill().activate_on_trigger(*input->cause, w.trading());
    expect_halted(w, rep, Cause::RECONCILIATION_MISMATCH, G::HALTED, submits, 10,
                  manual_order ? "s7 reconciliation mismatch" : "s8 position mismatch");
    g_runbook_rows_covered.insert(manual_order ? "External / manual order detected"
                                               : "Position mismatch");
}

// Scenario 9: loss/drawdown breach.
void scenario_loss_breach()
{
    World w;
    const auto res = w.evaluate(1, Conditions{.daily_loss = *d::Money::parse("10000.0001")});
    check(blocked(res) && has_code(res, Code::RMS_DAILY_LOSS), "s9: RMS_DAILY_LOSS");
    const std::size_t before = ks_records_of(w.journal()).size();
    const std::uint64_t submits = w.port().submits();
    const auto rep = w.kill().activate_on_loss_breach(w.trading());
    expect_halted(w, rep, Cause::KILL_SWITCH, G::HALTED, submits, 10, "s9 loss breach");
    check(rep.source == Src::LOSS_LIMIT_BREACH && w.kill().source() == Src::LOSS_LIMIT_BREACH,
          "s9: loss-breach source");
    expect_activation_records(ks_records_of(w.journal()), before, Src::LOSS_LIMIT_BREACH,
                              Cause::KILL_SWITCH, G::PAPER, G::HALTED, "s9");
}

// Scenario 10: no automated re-enable.
void scenario_no_automated_reenable()
{
    World w;
    (void)w.kill().activate_on_trigger(Cause::MARKET_DATA_INVALID, w.trading());
    // No authority for operator zero; reset needs an authority (compile-time
    // checks above).
    check(!authority(d::OperatorId{0}).has_value(), "s10: no authority for operator zero");
    // Recovery without an operator, or with operator zero, is malformed.
    auto t = w.trading().apply(d::TradingInput::recovery(d::OperatorId{0}, true, at(0)));
    check(t.outcome == d::TradingTransitionOutcome::INVALID &&
              t.invalid_reason == d::TradingInvalidReason::MALFORMED_INPUT &&
              w.trading().state() == G::HALTED,
          "s10: recovery with operator zero refused");
    t = w.trading().apply(d::TradingInput{TrE::OPERATOR_RECOVERY, at(0), std::nullopt, std::nullopt,
                                          std::nullopt, true});
    check(t.invalid_reason == d::TradingInvalidReason::MALFORMED_INPUT &&
              w.trading().state() == G::HALTED,
          "s10: recovery without an operator refused");
    // Recovery from the controller while the latch is set: CAUSE_NOT_CLEARED.
    t = w.trading().apply(w.kill().recovery_input(operator_id));
    check(t.invalid_reason == d::TradingInvalidReason::CAUSE_NOT_CLEARED &&
              w.trading().state() == G::HALTED,
          "s10: recovery while latched refused");
    // No shortcut: MATCH or enable in HALTED fail closed and stay HALTED.
    t = w.trading().apply(d::TradingInput::signal(TrE::RECONCILIATION_MATCH, at(0)));
    check(t.outcome == d::TradingTransitionOutcome::INVALID && w.trading().state() == G::HALTED,
          "s10: MATCH in HALTED refused");
    t = w.trading().apply(
        d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id, G::PAPER, at(0)));
    check(t.outcome == d::TradingTransitionOutcome::INVALID && w.trading().state() == G::HALTED,
          "s10: enable in HALTED refused");
    // Further activations never clear the latch.
    (void)w.kill().activate_on_loss_breach(w.trading());
    (void)w.kill().activate_by_operator(operator_id, "again", w.trading());
    check(w.kill().is_active() && w.kill().cause() == Cause::MARKET_DATA_INVALID,
          "s10: activations never clear the latch");
    check(blocked(w.evaluate(50, Conditions{.state = State::PAPER})),
          "s10: still blocked in PAPER");
}

// Scenario 11: two-step recovery.
void scenario_two_step_recovery()
{
    World w;
    (void)w.kill().activate_on_trigger(Cause::RECONCILIATION_MISMATCH, w.trading());
    w.set_time(1 * ms);
    auto t = w.trading().apply(w.kill().recovery_input(operator_id));
    check(t.invalid_reason == d::TradingInvalidReason::CAUSE_NOT_CLEARED &&
              w.trading().state() == G::HALTED,
          "s11: recovery before the reset fails with CAUSE_NOT_CLEARED");
    const auto auth = authority();
    expect_ks_ok(w.kill().reset(*auth, "mismatch root cause documented", w.trading()),
                 "s11: reset");
    check(!w.kill().is_active() && w.trading().state() == G::HALTED,
          "s11: latch clear, still HALTED");
    const auto halted = w.evaluate(1);
    check(blocked(halted) && has_code(halted, Code::RMS_TRADING_DISABLED) &&
              !has_code(halted, Code::RMS_KILL_SWITCH),
          "s11: HALTED still rejects (RMS_TRADING_DISABLED, not RMS_KILL_SWITCH)");
    t = w.trading().apply(w.kill().recovery_input(operator_id));
    check(t.outcome == d::TradingTransitionOutcome::APPLIED &&
              w.trading().state() == G::RECONCILING,
          "s11: OPERATOR_RECOVERY -> RECONCILING");
    // Enable before MATCH fails closed back to HALTED.
    t = w.trading().apply(
        d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id, G::PAPER, at(1 * ms)));
    check(t.invalid_reason == d::TradingInvalidReason::RECONCILIATION_MATCH_MISSING &&
              w.trading().state() == G::HALTED,
          "s11: enable before MATCH refused (HALTED)");
    (void)w.trading().apply(w.kill().recovery_input(operator_id));
    check(blocked(w.evaluate(2)), "s11: RECONCILING rejects");
    (void)w.trading().apply(d::TradingInput::signal(TrE::RECONCILIATION_MATCH, at(1 * ms)));
    check(w.trading().state() == G::RECONCILING && blocked(w.evaluate(3)),
          "s11: MATCH alone enables nothing");
    t = w.trading().apply(
        d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id, G::PAPER, at(1 * ms)));
    check(t.outcome == d::TradingTransitionOutcome::APPLIED && w.trading().state() == G::PAPER,
          "s11: HUMAN_ENABLE -> PAPER");
    const auto resumed = w.evaluate(4);
    check(resumed.status == r::EvaluationStatus::APPROVED && resumed.request.has_value(),
          "s11: trading resumes only after the full path");
}

// Scenario 12: order state unknown (send timeout).
void scenario_order_state_unknown()
{
    World w;
    const auto id =
        w.order(1, ad::OrderScript{{sig(1 * ms, T::ACK)},
                                   std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_CONFIRMED)},
                                   ad::SubmitFate::RESPONSES_LOST});
    w.set_time(5 * ms);
    (void)w.step();
    check(id.has_value(), "s12: order sent");
    if (id) {
        const auto tr = w.apply(*id, d::OrderInput::signal(TE::SEND_OUTCOME_UNKNOWN, at(5 * ms)));
        check(tr.to == S::SUBMITTED_UNKNOWN, "s12: send timeout -> SUBMITTED_UNKNOWN");
    }
    const std::uint64_t submits = w.port().submits();
    const auto rep = w.kill().activate_on_trigger(Cause::ORDER_STATE_UNKNOWN, w.trading());
    expect_halted(w, rep, Cause::ORDER_STATE_UNKNOWN, G::HALTED, submits, 10,
                  "s12 order state unknown");
    check(w.port().cancels() == 1u, "s12: cancel requested for the unknown order");
    g_runbook_rows_covered.insert("Unknown order state");
}

// Scenario 13: invalid order transition.
void scenario_invalid_order_transition()
{
    World w;
    const auto id = w.order(1);
    w.set_time(2 * ms);
    (void)w.step();
    if (id) {
        const auto tr = w.apply(*id, d::OrderInput::signal(TE::RMS_APPROVE, at(2 * ms)));
        check(tr.outcome == d::TransitionOutcome::INVALID && tr.to == S::RECONCILIATION_REQUIRED,
              "s13: invalid order input -> RECONCILIATION_REQUIRED");
    }
    const std::uint64_t submits = w.port().submits();
    const auto rep = w.kill().activate_on_trigger(Cause::INVALID_ORDER_TRANSITION, w.trading());
    expect_halted(w, rep, Cause::INVALID_ORDER_TRANSITION, G::HALTED, submits, 10,
                  "s13 invalid order transition");
    g_runbook_rows_covered.insert("Invalid order transition");
}

// Scenario 14: process crash and host reboot.
void scenario_restart()
{
    World w;
    (void)w.order(1);
    w.set_time(1 * sec);
    const auto approved = w.evaluate(2);  // Approved, not yet sent at the crash.
    const std::optional<d::ExecutionRequest> stale = approved.request;
    check(stale.has_value(), "s14: a request approved before the crash");
    (void)w.kill().activate_by_operator(operator_id, "before crash", w.trading());
    // Crash: the process restarts. The trading state machine starts in BOOT;
    // the latch is not persisted, and the journal keeps the activation.
    auto trading = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(10 * ms));
    RecordingPort port;
    port.submit_with(std::nullopt);
    // The new controller's epoch is seeded above every epoch used before.
    const d::KillSwitchEpoch seed = *w.kill().epoch().next();
    auto restarted =
        ks::KillSwitchController::create(w.journal(), port, w.sink(), w.clock(), ks_producer, seed);
    check(restarted && !restarted->is_active(), "s14: new controller starts clear");
    // A request approved before the crash and never sent stays unsendable.
    if (restarted) {
        const auto sent = restarted->send(*stale);
        check(sent.status == ks::SendStatus::BLOCKED &&
                  sent.refusal == ks::SendRefusal::EPOCH_MISMATCH && port.submits() == 0u,
              "s14: a request approved before the crash is refused after the restart");
    }
    check(trading.state() == G::BOOT, "s14: restart -> BOOT, no trading state resumed");
    const auto res = w.evaluate(10, Conditions{.state = State::BOOT});
    check(blocked(res) && has_code(res, Code::RMS_TRADING_DISABLED), "s14: BOOT rejects intents");
    auto recs = ks_records_of(w.journal());
    while (!recs.empty() && recs.back().type == AT::BLOCKED_BY_KILL_SWITCH) {
        recs.pop_back();  // The refusal above, journaled by the new controller.
    }
    const auto last =
        recs.empty() ? std::nullopt : ks::decode_kill_switch_record(recs.back().payload);
    check(last && last->action == Act::CANCEL_SUMMARY && last->reason == "before crash",
          "s14: journal ends with the activation; no reset recorded");
    // No shortcut from BOOT to an operating mode: an enable fails closed.
    auto copy = trading;
    const auto t = copy.apply(
        d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id, G::PAPER, at(10 * ms)));
    check(t.outcome == d::TradingTransitionOutcome::INVALID && copy.state() == G::DISABLED,
          "s14: enable from BOOT refused (DISABLED)");
    // Host reboot: the new time monitor has no observation, so time is not
    // yet reliable and RMS rejects.
    auto monitor = d::TimeReliabilityMonitor::create(d::Duration{sec});
    check(monitor && monitor->status() == d::TimeHealth::NO_OBSERVATION,
          "s14: reboot: clock reliability not established");
    const auto unclocked =
        w.evaluate(11, Conditions{.time_health = monitor->status(), .state = State::PAPER});
    check(blocked(unclocked) && has_code(unclocked, Code::RMS_TIME_UNRELIABLE),
          "s14: reboot: RMS_TIME_UNRELIABLE until the clock is checked");
    // The full path is needed again: BOOT -> ... -> RECONCILING -> MATCH ->
    // HUMAN_ENABLE.
    (void)trading.apply(d::TradingInput::signal(TrE::CONFIG_LOADED, at(10 * ms)));
    (void)trading.apply(d::TradingInput::signal(TrE::SELF_TESTS_PASSED, at(10 * ms)));
    (void)trading.apply(d::TradingInput::signal(TrE::WARMUP_COMPLETE, at(10 * ms)));
    check(trading.state() == G::RECONCILING && !trading.reconciliation_matched(),
          "s14: reconciliation required after restart");
    g_runbook_rows_covered.insert("Process crash");
    g_runbook_rows_covered.insert("Host reboot");
}

// Every FailClosedCause and every runbook section 2 row is simulated.
void test_coverage(const std::filesystem::path& root)
{
    for (const Cause c : d::all_fail_closed_causes) {
        check(g_causes_covered.contains(c),
              "cause covered by a scenario: " + std::string{d::to_string(c)});
    }
    check(g_causes_covered.size() == d::all_fail_closed_causes.size(),
          "every FailClosedCause covered");

    std::ifstream in(root / "docs" / "runbooks" / "kill-switch-and-recovery.md", std::ios::binary);
    check(static_cast<bool>(in), "runbook readable");
    std::string line;
    bool in_section = false;
    std::vector<std::string> rows;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("## ", 0) == 0) {
            in_section = line.rfind("## 2. Scenarios", 0) == 0;
            continue;
        }
        if (!in_section || line.rfind("| ", 0) != 0 || line.rfind("|---", 0) == 0) {
            continue;
        }
        const std::size_t end = line.find(" |", 2);
        const std::string name = line.substr(2, end == std::string::npos ? 0 : end - 2);
        if (name != "Scenario") {
            rows.push_back(name);
        }
    }
    check(rows.size() == 13u,
          "runbook section 2 has 13 scenario rows, found " + std::to_string(rows.size()));
    for (const std::string& row : rows) {
        check(g_runbook_rows_covered.contains(row), "runbook scenario simulated: " + row);
    }
    check(g_runbook_rows_covered.size() == rows.size(),
          "no simulated row missing from the runbook");
}

// ---------------------------------------------------------------------------
// Send gate and latch epoch (TPLAT-052; ADR-0003 D9-D11)
// ---------------------------------------------------------------------------

std::string describe(const ks::SendResult& r)
{
    std::string out{ks::to_string(r.status)};
    if (r.refusal) {
        out += " " + std::string{ks::to_string(*r.refusal)};
    }
    if (r.register_error) {
        out += " " + std::string{ks::to_string(*r.register_error)};
    }
    if (r.port_error) {
        out += " " + std::string{ex::to_string(*r.port_error)};
    }
    return out;
}

// Exactly the field named for the status is present.
bool well_formed(const ks::SendResult& r)
{
    switch (r.status) {
    case ks::SendStatus::SENT:
        return !r.refusal && !r.register_error && !r.port_error && !r.journal_failure;
    case ks::SendStatus::BLOCKED:
        return r.refusal && !r.register_error && !r.port_error;
    case ks::SendStatus::NOT_REGISTERED:
        return !r.refusal && r.register_error && !r.port_error && !r.journal_failure;
    case ks::SendStatus::PORT_REFUSED:
        return !r.refusal && !r.register_error && r.port_error && !r.journal_failure;
    }
    return false;
}

ks::BlockedSendRecord blocked_record(ks::SendRefusal refusal, const d::ExecutionRequest& request,
                                     d::KillSwitchEpoch current, d::Timestamp when)
{
    return ks::BlockedSendRecord{refusal,
                                 request.client_order_id(),
                                 request.decision_id(),
                                 request.intent_id(),
                                 request.kill_switch_epoch(),
                                 current,
                                 when};
}

void test_epoch_rules()
{
    // Every activation moves the epoch forward, also one while the latch is
    // set; every successful reset moves it; a refused reset does not.
    Unit u;
    auto m = machine_in(State::PAPER);
    const auto auth = authority();
    check(u.ctl->epoch() == d::KillSwitchEpoch{1}, "epoch: starts at the seed");
    expect_ks_error(u.ctl->reset(*auth, "nothing", m), KE::NOT_ACTIVE, "epoch: reset while clear");
    check(u.ctl->epoch() == d::KillSwitchEpoch{1}, "epoch: refused reset leaves it");
    (void)u.ctl->activate_on_trigger(Cause::MARKET_DATA_INVALID, m);
    check(u.ctl->epoch() == d::KillSwitchEpoch{2}, "epoch: trip moves it to 2");
    (void)u.ctl->activate_by_operator(operator_id, "again", m);
    check(u.ctl->epoch() == d::KillSwitchEpoch{3}, "epoch: repeated trip moves it to 3");
    (void)u.ctl->activate_on_loss_breach(m);
    check(u.ctl->epoch() == d::KillSwitchEpoch{4}, "epoch: loss breach moves it to 4");
    expect_ks_error(u.ctl->reset(*auth, "", m), KE::INVALID_REASON, "epoch: bad reason");
    check(u.ctl->epoch() == d::KillSwitchEpoch{4} && u.ctl->is_active(),
          "epoch: a refused reset leaves it and the latch");
    {
        // A reset that cannot be journaled leaves the epoch too (the journal
        // then halts, so this uses its own controller).
        Unit f;
        auto mf = machine_in(State::PAPER);
        (void)f.ctl->activate_on_trigger(Cause::KILL_SWITCH, mf);
        f.journal.fail_next_append(a::MemoryFault::WRITE_FAILED);
        expect_ks_error(f.ctl->reset(*auth, "journal down", mf), KE::JOURNAL_UNAVAILABLE,
                        "epoch: reset journal failure");
        check(f.ctl->epoch() == d::KillSwitchEpoch{2} && f.ctl->is_active(),
              "epoch: a reset that is not durable leaves it and the latch");
    }
    expect_ks_ok(u.ctl->reset(*auth, "cleared", m), "epoch: reset");
    check(u.ctl->epoch() == d::KillSwitchEpoch{5} && !u.ctl->is_active(),
          "epoch: reset moves it to 5 and clears the latch");
    (void)u.ctl->activate_on_trigger(Cause::KILL_SWITCH, m);
    check(u.ctl->epoch() == d::KillSwitchEpoch{6}, "epoch: trip after reset moves it to 6");
    check(u.port.submits() == 0u, "epoch: nothing sent");

    // Exhaustion: one below the top, a trip reaches the top; reset is then
    // refused for good, and the latch stays set.
    constexpr std::uint64_t top = ~std::uint64_t{0};
    a::MemoryJournal journal;
    d::ManualClock clock{at(0)};
    RecordingPort port{&journal};
    port.submit_with(std::nullopt);
    FakeSink sink;
    auto near = ks::KillSwitchController::create(journal, port, sink, clock, ks_producer,
                                                 d::KillSwitchEpoch{top - 1});
    check(near && !near->epoch_exhausted(), "exhaustion: one below the top is not exhausted");
    if (!near) {
        return;
    }
    auto m2 = machine_in(State::PAPER);
    const auto rep = near->activate_on_trigger(Cause::KILL_SWITCH, m2);
    check(rep.newly_activated && near->epoch() == d::KillSwitchEpoch{top} &&
              near->epoch_exhausted(),
          "exhaustion: the trip reaches the top");
    const std::uint64_t records = journal.head().record_count;
    expect_ks_error(near->reset(*auth, "try", m2), KE::EPOCH_EXHAUSTED,
                    "exhaustion: reset refused");
    check(near->is_active() && journal.head().record_count == records && sink.records().empty(),
          "exhaustion: latch stays set; nothing journaled or sunk");
    (void)near->activate_by_operator(operator_id, "again", m2);
    check(near->epoch() == d::KillSwitchEpoch{top} && near->is_active(),
          "exhaustion: a further trip leaves the epoch at the top");
    Requests q;
    const auto request = q.issue(1, d::KillSwitchEpoch{top});
    const auto sent = near->send(request);
    check(sent.status == ks::SendStatus::BLOCKED && sent.refusal == ks::SendRefusal::LATCH_SET &&
              port.submits() == 0u,
          "exhaustion: a request at the top epoch is refused (latch set for good)");

    // Seeded at the top: clear and usable until the first trip, then latched
    // for good.
    a::MemoryJournal journal3;
    RecordingPort port3{&journal3};
    port3.submit_with(std::nullopt);
    FakeSink sink3;
    auto top_ctl = ks::KillSwitchController::create(journal3, port3, sink3, clock, ks_producer,
                                                    d::KillSwitchEpoch{top});
    check(top_ctl && top_ctl->epoch_exhausted() && !top_ctl->is_active(),
          "exhaustion: seeded at the top, clear but exhausted");
    if (!top_ctl) {
        return;
    }
    const auto at_top = top_ctl->send(q.issue(2, d::KillSwitchEpoch{top}));
    check(at_top.status == ks::SendStatus::SENT && port3.submits() == 1u,
          "exhaustion: seeded at the top, a current request is sent while clear");
    auto m3 = machine_in(State::PAPER);
    (void)top_ctl->activate_on_trigger(Cause::KILL_SWITCH, m3);
    expect_ks_error(top_ctl->reset(*auth, "try", m3), KE::EPOCH_EXHAUSTED,
                    "exhaustion: seeded at the top, reset refused after a trip");
    check(top_ctl->is_active() && top_ctl->epoch() == d::KillSwitchEpoch{top},
          "exhaustion: seeded at the top, latched for good");
    // Reset order of checks: NOT_ACTIVE comes before EPOCH_EXHAUSTED.
    a::MemoryJournal journal4;
    RecordingPort port4{&journal4};
    FakeSink sink4;
    auto clear_top = ks::KillSwitchController::create(journal4, port4, sink4, clock, ks_producer,
                                                      d::KillSwitchEpoch{top});
    if (clear_top) {
        expect_ks_error(clear_top->reset(*auth, "x", m3), KE::NOT_ACTIVE,
                        "exhaustion: reset while clear is NOT_ACTIVE");
    }
}

// The send matrix: latch {clear, set} x request epoch {current, older, newer}.
// Each case starts from epoch 3 (one trip and one reset); a set latch is one
// more trip (epoch 4).
void test_send_matrix()
{
    const auto auth = authority();
    std::uint64_t intent = 1;
    for (const bool latch : {false, true}) {
        for (const int offset : {0, -1, 1, -2}) {
            Unit u;
            u.port.submit_with(std::nullopt);
            Requests q;
            auto m = machine_in(State::PAPER);
            (void)u.ctl->activate_on_trigger(Cause::KILL_SWITCH, m);
            expect_ks_ok(u.ctl->reset(*auth, "drill over", m), "matrix: reset");
            if (latch) {
                (void)u.ctl->activate_on_trigger(Cause::EXECUTION_DISCONNECT, m);
            }
            const d::KillSwitchEpoch current = u.ctl->epoch();
            const std::string label = std::string{"matrix latch "} + (latch ? "set" : "clear") +
                                      " offset " + std::to_string(offset) + ": ";
            check(current == d::KillSwitchEpoch{latch ? 4u : 3u}, label + "current epoch");
            const d::KillSwitchEpoch epoch{
                static_cast<std::uint64_t>(static_cast<std::int64_t>(current.value()) + offset)};
            const d::ExecutionRequest request = q.issue(intent++, epoch);
            u.clock.set_time(at(7 * ms));
            const std::uint64_t records = u.journal.head().record_count;
            const std::size_t working = u.ctl->working_order_count();

            const ks::SendResult res = u.ctl->send(request);

            const std::optional<ks::SendRefusal> want =
                latch         ? std::optional<ks::SendRefusal>{ks::SendRefusal::LATCH_SET}
                : offset != 0 ? std::optional<ks::SendRefusal>{ks::SendRefusal::EPOCH_MISMATCH}
                              : std::nullopt;
            check(well_formed(res), label + "result well formed: " + describe(res));
            if (!want) {
                check(res.status == ks::SendStatus::SENT, label + "SENT, got " + describe(res));
                check(u.port.submits() == 1u &&
                          u.port.submitted() == std::vector<d::OrderId>{request.client_order_id()},
                      label + "submitted once, this request");
                check(u.ctl->working_order_count() == working + 1u &&
                          u.ctl->in_flight_count() == 1u,
                      label + "registered as working and in flight");
                check(u.journal.head().record_count == records, label + "nothing journaled");
                continue;
            }
            check(res.status == ks::SendStatus::BLOCKED && res.refusal == want &&
                      !res.journal_failure,
                  label + "BLOCKED " + std::string{ks::to_string(*want)} + ", got " +
                      describe(res));
            check(u.port.submits() == 0u, label + "nothing submitted");
            check(u.ctl->working_order_count() == working && u.ctl->in_flight_count() == 0u,
                  label + "nothing registered");
            check(u.journal.head().record_count == records + 1u && u.sink.records().empty(),
                  label + "one record journaled, nothing sunk");
            const auto refusals = blocked_records_of(u.journal);
            check(refusals.size() == 1u &&
                      refusals[0] == blocked_record(*want, request, current, at(7 * ms)),
                  label + "BLOCKED_BY_KILL_SWITCH record contents");
            check(u.ctl->epoch() == current && u.ctl->is_active() == latch,
                  label + "a refusal changes neither epoch nor latch");
        }
    }
}

// Trip timing: before the issue (RMS rejects), between the issue and the send
// (the gate refuses, also after a reset), and after the send (in flight).
void test_send_trip_timing()
{
    Unit u;
    u.port.submit_with(std::nullopt);
    Requests q;
    auto m = machine_in(State::PAPER);
    const auto auth = authority();

    // Between issue and send.
    const d::ExecutionRequest r1 = q.issue(1, u.ctl->epoch());
    (void)u.ctl->activate_by_operator(operator_id, "trip between issue and send", m);
    const auto while_set = u.ctl->send(r1);
    check(while_set.status == ks::SendStatus::BLOCKED &&
              while_set.refusal == ks::SendRefusal::LATCH_SET,
          "timing: issued before the trip, sent while set: LATCH_SET");
    expect_ks_ok(u.ctl->reset(*auth, "cleared", m), "timing: reset");
    // Never sent after the reset, nor is a copy (ADR-0003 D10).
    const d::ExecutionRequest copy = r1;
    for (const d::ExecutionRequest* r : {&r1, &copy}) {
        const auto after_reset = u.ctl->send(*r);
        check(after_reset.status == ks::SendStatus::BLOCKED &&
                  after_reset.refusal == ks::SendRefusal::EPOCH_MISMATCH,
              "timing: the blocked request is refused after the reset (EPOCH_MISMATCH)");
    }
    check(u.port.submits() == 0u, "timing: the blocked request was never submitted");
    // A new decision at the current epoch is sent.
    const d::ExecutionRequest r2 = q.issue(2, u.ctl->epoch());
    const auto fresh = u.ctl->send(r2);
    check(fresh.status == ks::SendStatus::SENT && u.port.submits() == 1u,
          "timing: a new request at the current epoch is sent");
    const auto refusals = blocked_records_of(u.journal);
    check(refusals.size() == 3u && refusals[0].refusal == ks::SendRefusal::LATCH_SET &&
              refusals[1].refusal == ks::SendRefusal::EPOCH_MISMATCH &&
              refusals[2].refusal == ks::SendRefusal::EPOCH_MISMATCH &&
              refusals[0].request_epoch == d::KillSwitchEpoch{1} &&
              refusals[0].current_epoch == d::KillSwitchEpoch{2} &&
              refusals[1].current_epoch == d::KillSwitchEpoch{3},
          "timing: three refusals journaled with both epochs");

    // After the send: in flight at the trip, cancelled at once, listed apart.
    const auto rep = u.ctl->activate_on_trigger(Cause::ORDER_STATE_UNKNOWN, m);
    check(rep.cancels.working_orders == 1u && rep.cancels.in_flight_orders == 1u &&
              rep.cancels.sent == 1u && rep.cancels.sent_orders.empty() &&
              rep.cancels.in_flight_sent == std::vector<d::OrderId>{r2.client_order_id()},
          "timing: the in-flight order is cancelled and listed apart");
    // A second send of the same request while set: refused, not resent.
    const auto resend = u.ctl->send(r2);
    check(resend.status == ks::SendStatus::BLOCKED && u.port.submits() == 1u,
          "timing: no resend while set");

    // Before the issue: RMS sees the latch and rejects (World covers the
    // real wiring); a request issued from stale inputs (latch clear, current
    // epoch) is still refused by the latch.
    const d::ExecutionRequest stale_inputs = q.issue(3, u.ctl->epoch());
    const auto refused = u.ctl->send(stale_inputs);
    check(refused.status == ks::SendStatus::BLOCKED &&
              refused.refusal == ks::SendRefusal::LATCH_SET && u.port.submits() == 1u,
          "timing: a current-epoch request is still refused while the latch is set");
    expect_ks_ok(u.ctl->reset(*auth, "cleared again", m), "timing: second reset");
    const auto after = u.ctl->send(stale_inputs);
    check(after.status == ks::SendStatus::BLOCKED &&
              after.refusal == ks::SendRefusal::EPOCH_MISMATCH,
          "timing: issued while set, refused after the reset too");
}

void test_send_failures()
{
    // The port refuses: deregistered, nothing journaled.
    {
        Unit u;  // RecordingPort refuses sends with ADAPTER_FAILED.
        Requests q;
        const d::ExecutionRequest r = q.issue(1, u.ctl->epoch());
        const auto res = u.ctl->send(r);
        check(res.status == ks::SendStatus::PORT_REFUSED && res.port_error == E::ADAPTER_FAILED &&
                  well_formed(res),
              "failure: port refusal reported, got " + describe(res));
        check(u.port.submits() == 1u && u.ctl->working_order_count() == 0u &&
                  u.ctl->in_flight_count() == 0u && u.journal.head().record_count == 0u,
              "failure: port refusal deregisters; nothing journaled");
        u.port.submit_with(E::REQUEST_EXPIRED);
        const auto expired = u.ctl->send(r);
        check(expired.status == ks::SendStatus::PORT_REFUSED &&
                  expired.port_error == E::REQUEST_EXPIRED && u.ctl->working_order_count() == 0u,
              "failure: REQUEST_EXPIRED passed to the caller (APPROVAL_EXPIRED)");
        u.port.submit_with(std::nullopt);
        check(u.ctl->send(r).status == ks::SendStatus::SENT,
              "failure: after a refusal the same request can be sent");
    }
    // The same request twice: the second is not registered and not sent.
    {
        Unit u;
        u.port.submit_with(std::nullopt);
        Requests q;
        const d::ExecutionRequest r = q.issue(1, u.ctl->epoch());
        check(u.ctl->send(r).status == ks::SendStatus::SENT, "failure: first send");
        const auto twice = u.ctl->send(r);
        check(twice.status == ks::SendStatus::NOT_REGISTERED &&
                  twice.register_error == KE::DUPLICATE_ORDER && well_formed(twice) &&
                  u.port.submits() == 1u,
              "failure: a second send of the request is not registered or submitted");
        // An order already registered by reconciliation is not sent either.
        const d::ExecutionRequest r2 = q.issue(2, u.ctl->epoch());
        expect_ks_ok(u.ctl->register_working_order(r2.client_order_id()), "failure: register");
        const auto known = u.ctl->send(r2);
        check(known.status == ks::SendStatus::NOT_REGISTERED &&
                  known.register_error == KE::DUPLICATE_ORDER && u.port.submits() == 1u,
              "failure: a request for a registered order is not submitted");
    }
    // The journal fails while blocking: still refused; the record goes to the
    // secondary sink and the caller gets the failure.
    for (const a::MemoryFault fault : {a::MemoryFault::WRITE_FAILED, a::MemoryFault::PARTIAL_WRITE,
                                       a::MemoryFault::SYNC_FAILED}) {
        Unit u;
        u.port.submit_with(std::nullopt);
        Requests q;
        auto m = machine_in(State::PAPER);
        const d::ExecutionRequest r = q.issue(1, u.ctl->epoch());
        (void)u.ctl->activate_on_trigger(Cause::KILL_SWITCH, m);
        u.clock.set_time(at(3 * ms));
        const std::uint64_t records = u.journal.head().record_count;
        u.journal.fail_next_append(fault);
        const auto res = u.ctl->send(r);
        const std::string label = "journal fault " + std::to_string(static_cast<int>(fault));
        check(res.status == ks::SendStatus::BLOCKED && res.refusal == ks::SendRefusal::LATCH_SET &&
                  res.journal_failure.has_value() && well_formed(res),
              label + ": still refused, failure reported");
        check(u.port.submits() == 0u && u.ctl->working_order_count() == 0u,
              label + ": nothing submitted or registered");
        check(u.sink.records().size() == 1u &&
                  u.sink.records()[0].type == AT::BLOCKED_BY_KILL_SWITCH &&
                  u.sink.records()[0].at == at(3 * ms) && !u.sink.records()[0].record &&
                  !u.sink.records()[0].transition &&
                  u.sink.records()[0].blocked ==
                      blocked_record(ks::SendRefusal::LATCH_SET, r, u.ctl->epoch(), at(3 * ms)) &&
                  res.journal_failure && u.sink.records()[0].failure == *res.journal_failure,
              label + ": the record is in the secondary sink");
        check(u.journal.head().record_count <= records + 1u,
              label + ": at most the failed record reached the journal");
    }
}

void test_in_flight()
{
    Unit u;
    u.port.submit_with(std::nullopt);
    Requests q;
    auto m = machine_in(State::PAPER);
    expect_ks_ok(u.ctl->register_working_order(d::OrderId{500}), "in flight: register 500");
    check(u.ctl->in_flight_count() == 0u, "in flight: a registered order is not in flight");
    const d::ExecutionRequest r1 = q.issue(1, u.ctl->epoch());
    const d::ExecutionRequest r2 = q.issue(2, u.ctl->epoch());
    check(u.ctl->send(r1).status == ks::SendStatus::SENT &&
              u.ctl->send(r2).status == ks::SendStatus::SENT,
          "in flight: two orders sent");
    check(u.ctl->working_order_count() == 3u && u.ctl->in_flight_count() == 2u,
          "in flight: three working, two in flight");
    expect_ks_error(u.ctl->order_acknowledged(d::OrderId{777}), KE::UNKNOWN_ORDER,
                    "in flight: acknowledge an unknown order");
    expect_ks_ok(u.ctl->order_acknowledged(d::OrderId{500}),
                 "in flight: acknowledge an order not in flight");
    expect_ks_ok(u.ctl->order_acknowledged(r2.client_order_id()), "in flight: acknowledge r2");
    expect_ks_ok(u.ctl->order_acknowledged(r2.client_order_id()), "in flight: acknowledge twice");
    check(u.ctl->in_flight_count() == 1u && u.ctl->working_order_count() == 3u,
          "in flight: one left in flight, still three working");

    const auto rep = u.ctl->activate_on_trigger(Cause::EXECUTION_DISCONNECT, m);
    const auto& c = rep.cancels;
    check(c.working_orders == 3u && c.in_flight_orders == 1u && c.sent == 3u &&
              c.sent_orders == std::vector<d::OrderId>{d::OrderId{500}, r2.client_order_id()} &&
              c.in_flight_sent == std::vector<d::OrderId>{r1.client_order_id()} &&
              c.failures.empty() && c.in_flight_failures.empty() && !c.lists_truncated,
          "in flight: cancels sent to all, the in-flight order listed apart");
    check(u.port.cancels().size() == 3u, "in flight: three cancels through the port");
    const auto recs = ks_records_of(u.journal);
    const auto alert =
        recs.size() < 3 ? std::nullopt : ks::decode_kill_switch_record(recs[2].payload);
    check(alert && alert->working_orders == 3u && alert->cancels_sent == 3u &&
              alert->cancels_failed == 0u,
          "in flight: alert counts every cancel");

    // Failed cancels are split the same way, and both count as failed.
    Unit v;
    v.port.submit_with(std::nullopt);
    Requests q2;
    auto m2 = machine_in(State::PAPER);
    expect_ks_ok(v.ctl->register_working_order(d::OrderId{600}), "in flight: register 600");
    const d::ExecutionRequest r3 = q2.issue(3, v.ctl->epoch());
    check(v.ctl->send(r3).status == ks::SendStatus::SENT, "in flight: r3 sent");
    v.port.fail_with(E::VENUE_UNREACHABLE);
    const auto failed = v.ctl->activate_on_trigger(Cause::EXECUTION_DISCONNECT, m2);
    check(failed.cancels.sent == 0u &&
              failed.cancels.failures ==
                  std::vector<ks::CancelFailure>{{d::OrderId{600}, E::VENUE_UNREACHABLE}} &&
              failed.cancels.in_flight_failures ==
                  std::vector<ks::CancelFailure>{{r3.client_order_id(), E::VENUE_UNREACHABLE}} &&
              failed.cancels.in_flight_sent.empty() && failed.cancels.sent_orders.empty(),
          "in flight: failed cancels split acknowledged / in flight");
    const auto v_recs = ks_records_of(v.journal);
    const auto v_alert =
        v_recs.size() < 3 ? std::nullopt : ks::decode_kill_switch_record(v_recs[2].payload);
    check(v_alert && v_alert->cancels_failed == 2u, "in flight: alert counts both failed cancels");
    // Retry: the in-flight order's cancel is listed apart again.
    v.port.fail_with(std::nullopt);
    const auto retry = v.ctl->request_cancels();
    check(retry.sent == 2u && retry.in_flight_orders == 1u &&
              retry.in_flight_sent == std::vector<d::OrderId>{r3.client_order_id()} &&
              retry.sent_orders == std::vector<d::OrderId>{d::OrderId{600}},
          "in flight: retried cancels listed the same way");
    // Terminal: no longer working or in flight.
    expect_ks_ok(v.ctl->order_terminal(r3.client_order_id()), "in flight: r3 terminal");
    check(v.ctl->in_flight_count() == 0u && v.ctl->working_order_count() == 1u,
          "in flight: a terminal order leaves both sets");
    expect_ks_error(v.ctl->order_acknowledged(r3.client_order_id()), KE::UNKNOWN_ORDER,
                    "in flight: a terminal order is unknown");
}

void test_blocked_encoding()
{
    const ks::BlockedSendRecord rec{ks::SendRefusal::EPOCH_MISMATCH,
                                    d::OrderId{0x0102030405060708u},
                                    d::RiskDecisionId{5'001},
                                    d::IntentId{7},
                                    d::KillSwitchEpoch{2},
                                    d::KillSwitchEpoch{3},
                                    at(9)};
    const auto enc = ks::encode_blocked_send(rec);
    check(enc.has_value() && enc->size() == ks::blocked_send_payload_bytes,
          "blocked: payload is 50 bytes");
    if (!enc) {
        return;
    }
    const std::vector<std::uint8_t>& b = *enc;
    const auto u64_at = [&b](std::size_t off) {
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < 8; ++i) {
            v |= static_cast<std::uint64_t>(b[off + i]) << (8 * i);
        }
        return v;
    };
    check(b[0] == 1u && b[1] == 1u && u64_at(2) == 0x0102030405060708u && b[2] == 0x08u &&
              u64_at(10) == 5'001u && u64_at(18) == 7u && u64_at(26) == 2u && u64_at(34) == 3u &&
              u64_at(42) == static_cast<std::uint64_t>(at(9).nanoseconds_since_epoch()),
          "blocked: field layout, little-endian");
    check(ks::decode_blocked_send(b) == rec, "blocked: round trip");
    ks::BlockedSendRecord latch = rec;
    latch.refusal = ks::SendRefusal::LATCH_SET;
    latch.request_epoch = latch.current_epoch;  // Equal epochs are allowed with the latch set.
    const auto latch_enc = ks::encode_blocked_send(latch);
    check(latch_enc && ks::decode_blocked_send(*latch_enc) == latch,
          "blocked: LATCH_SET with equal epochs round-trips");

    std::size_t refused_prefixes = 0;
    for (std::size_t n = 0; n < b.size(); ++n) {
        refused_prefixes += ks::decode_blocked_send(std::span{b.data(), n}) ? 0u : 1u;
    }
    check(refused_prefixes == b.size(), "blocked: every proper prefix refused");
    const auto refused = [](std::vector<std::uint8_t> bytes, std::string_view what) {
        check(!ks::decode_blocked_send(bytes), "blocked: decode refuses " + std::string{what});
    };
    auto x = b;
    x.push_back(0);
    refused(x, "a trailing byte");
    for (const std::uint8_t v : {std::uint8_t{0}, std::uint8_t{2}}) {
        x = b;
        x[0] = v;
        refused(x, "format version " + std::to_string(v));
    }
    x = b;
    x[1] = 2;
    refused(x, "an undefined refusal");
    for (const std::size_t off :
         {std::size_t{2}, std::size_t{10}, std::size_t{18}, std::size_t{26}, std::size_t{34}}) {
        x = b;
        for (std::size_t i = 0; i < 8; ++i) {
            x[off + i] = 0;
        }
        refused(x, "a zero ID or epoch at offset " + std::to_string(off));
    }
    x = b;
    x[26] = 3;  // Request epoch = current epoch with EPOCH_MISMATCH.
    refused(x, "EPOCH_MISMATCH with equal epochs");

    // The encoder refuses the same values.
    const auto encode_refuses = [](ks::BlockedSendRecord r, std::string_view what) {
        check(!ks::encode_blocked_send(r), "blocked: encode refuses " + std::string{what});
    };
    ks::BlockedSendRecord bad = rec;
    bad.refusal = static_cast<ks::SendRefusal>(2);
    encode_refuses(bad, "an undefined refusal");
    bad = rec;
    bad.client_order_id = d::OrderId{0};
    encode_refuses(bad, "a zero client order ID");
    bad = rec;
    bad.decision_id = d::RiskDecisionId{0};
    encode_refuses(bad, "a zero decision ID");
    bad = rec;
    bad.intent_id = d::IntentId{0};
    encode_refuses(bad, "a zero intent ID");
    bad = rec;
    bad.request_epoch = d::KillSwitchEpoch{0};
    encode_refuses(bad, "a zero request epoch");
    bad = rec;
    bad.current_epoch = d::KillSwitchEpoch{0};
    encode_refuses(bad, "a zero current epoch");
    bad = rec;
    bad.request_epoch = bad.current_epoch;
    encode_refuses(bad, "EPOCH_MISMATCH with equal epochs");
}

// The gate wired as orchestration would wire it, with the real RMS,
// simulated matcher, and order state machines.
void scenario_send_gate()
{
    World w;
    const std::uint64_t submits = w.port().submits();

    // 1. Approved at the current epoch and sent through the gate.
    const auto first = w.evaluate(1);
    check(first.request && first.request->kill_switch_epoch() == w.kill().epoch(),
          "gate: RMS issues the request at the controller's epoch");
    if (!first.request) {
        return;
    }
    const auto sent = w.gate_send(*first.request);
    const std::uint64_t id1 = first.request->client_order_id().value();
    check(sent.status == ks::SendStatus::SENT && w.port().submits() == submits + 1u &&
              w.machine(id1).state() == S::SUBMISSION_PENDING && w.kill().in_flight_count() == 1u,
          "gate: sent; order SUBMISSION_PENDING and in flight");
    w.set_time(2 * ms);
    expect_accepted(w.step(), "gate: ack delivered");
    check(w.machine(id1).state() == S::ACKNOWLEDGED && w.kill().in_flight_count() == 0u,
          "gate: acknowledged, no longer in flight");

    // 2. Approved, then sent before its ACK: in flight at the trip.
    w.set_time(1 * sec);
    const auto second = w.evaluate(2);
    // 3. Approved, then the latch trips before the send.
    w.set_time(2 * sec);
    const auto third = w.evaluate(3);
    check(second.request && third.request, "gate: two more approvals");
    if (!second.request || !third.request) {
        return;
    }
    check(w.gate_send(*second.request).status == ks::SendStatus::SENT, "gate: second sent");
    const std::uint64_t id2 = second.request->client_order_id().value();
    const std::uint64_t id3 = third.request->client_order_id().value();
    const auto rep = w.kill().activate_by_operator(operator_id, "operator kill", w.trading());
    check(rep.cancels.sent_orders == std::vector<d::OrderId>{d::OrderId{id1}} &&
              rep.cancels.in_flight_sent == std::vector<d::OrderId>{d::OrderId{id2}},
          "gate: trip cancels the acknowledged order and the in-flight one, apart");
    w.cancels_sent(rep.cancels);
    w.in_flight_unknown(rep.cancels);
    check(w.machine(id1).state() == S::CANCEL_PENDING &&
              w.machine(id2).state() == S::SUBMITTED_UNKNOWN,
          "gate: acknowledged -> CANCEL_PENDING; in flight -> SUBMITTED_UNKNOWN");
    const std::uint64_t before_blocked = w.port().submits();
    const auto refused3 = w.gate_send(*third.request);
    check(refused3.status == ks::SendStatus::BLOCKED &&
              refused3.refusal == ks::SendRefusal::LATCH_SET &&
              w.port().submits() == before_blocked && w.machine(id3).state() == S::RMS_REJECTED,
          "gate: approved before the trip, refused after it; SEND_BLOCKED -> RMS_REJECTED");
    // The journal holds the approval and then the refusal, for the same order.
    const auto all = w.journal().read_all();
    bool approval_first = false;
    bool refusal_after = false;
    if (all.has_value()) {
        for (const a::JournalRecord& rec : all.value()) {
            if (rec.type == AT::RISK_DECISION) {
                const auto dec = a::decode_risk_decision(rec.payload);
                approval_first = approval_first || (dec.has_value() &&
                                                    dec.value().client_order_id == d::OrderId{id3});
            }
            if (rec.type == AT::BLOCKED_BY_KILL_SWITCH && approval_first) {
                const auto b = ks::decode_blocked_send(rec.payload);
                refusal_after = b && b->client_order_id == d::OrderId{id3} &&
                                b->decision_id == third.decision->decision_id() &&
                                b->request_epoch == d::KillSwitchEpoch{1} &&
                                b->current_epoch == d::KillSwitchEpoch{2};
            }
        }
    }
    check(approval_first && refusal_after,
          "gate: RISK_DECISION approval journaled, then BLOCKED_BY_KILL_SWITCH for it");
    // A new intent is rejected by RMS (latch set; an order is unresolved).
    w.set_time(3 * sec);
    const auto probe = w.evaluate(4);
    check(blocked(probe) && has_code(probe, Code::RMS_KILL_SWITCH) &&
              has_code(probe, Code::RMS_RECONCILIATION_REQUIRED),
          "gate: RMS rejects new intents (kill switch, unresolved order)");
    // The blocked order's state machine takes no further send.
    const auto again = w.gate_send(*third.request);
    check(again.status == ks::SendStatus::BLOCKED && w.port().submits() == before_blocked,
          "gate: the blocked request is refused again, nothing sent");
}

// ---------------------------------------------------------------------------
// Source scans
// ---------------------------------------------------------------------------

constexpr std::array<std::string_view, 49> banned_tokens{
    // Ambient time.
    "system_clock",
    "steady_clock",
    "high_resolution_clock",
    "utc_clock",
    "tai_clock",
    "gps_clock",
    "file_clock",
    "<chrono>",
    "<ctime>",
    "<time.h>",
    "std::time(",
    "timespec_get",
    "gettimeofday",
    "clock_gettime",
    "GetSystemTime",
    "GetTickCount",
    "QueryPerformanceCounter",
    "SystemClock",
    // File and network I/O and environment.
    "<windows.h>",
    "<fstream>",
    "<iostream>",
    "<cstdio>",
    "<stdio.h>",
    "<filesystem>",
    "<io.h>",
    "<unistd.h>",
    "<winsock",
    "<sys/socket.h>",
    "WSAStartup",
    "socket(",
    "<netinet",
    "fopen",
    "CreateFile",
    "WriteFile",
    "ReadFile",
    "getenv",
    "printf",
    "std::cout",
    // Randomness.
    "<random>",
    "rand(",
    "random_device",
    "mt19937",
    // Threads (the controller is single-threaded).
    "<thread>",
    "<atomic>",
    "<mutex>",
    "std::thread",
    // Debug-only checks (runtime checks are required).
    "<cassert>",
    "assert(",
    "static_assert(false",
};

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::vector<std::string> banned_tokens_in(const std::string& text)
{
    std::vector<std::string> found;
    for (const std::string_view token : banned_tokens) {
        if (text.find(token) != std::string::npos) {
            found.emplace_back(token);
        }
    }
    return found;
}

std::vector<std::filesystem::path> sources_under(const std::filesystem::path& dir)
{
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        const auto ext = it->path().extension();
        if (it->is_regular_file() && (ext == ".hpp" || ext == ".cpp")) {
            files.push_back(it->path());
        }
    }
    check(!ec, "directory scanned without error: " + dir.string());
    return files;
}

void scan_kill_switch_file(const std::filesystem::path& file)
{
    const std::string text = read_text(file);
    for (const std::string& token : banned_tokens_in(text)) {
        check(false, "banned token '" + token + "' in " + file.string());
    }
    // Zero new intent: no request is issued here. Since TPLAT-052 the send
    // gate takes an RMS-issued ExecutionRequest and makes the one submit()
    // call (test_single_caller); nothing here can create a request.
    for (const std::string_view token :
         {"ExecutionRequestIssuer", "ExecutionIssuanceKey", "::issue(", "ExecutionRequest{",
          "ExecutionRequest(", "rms::", "trading_platform/rms/", "trading_platform/adapters/"}) {
        check(text.find(token) == std::string::npos,
              "no token '" + std::string{token} + "' in " + file.string());
    }
    // Includes: the standard library, domain, the journal port, the execution
    // port, and the kill switch's own header only.
    std::istringstream lines{text};
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("#include <trading_platform/", 0) == 0) {
            const bool allowed =
                line.rfind("#include <trading_platform/domain/", 0) == 0 ||
                line.rfind("#include <trading_platform/audit/journal.hpp>", 0) == 0 ||
                line.rfind("#include <trading_platform/execution/execution_port.hpp>", 0) == 0 ||
                line.rfind("#include <trading_platform/kill_switch/kill_switch.hpp>", 0) == 0;
            check(allowed, "allowed include in " + file.string() + ": " + line);
        } else if (line.rfind("#include \"", 0) == 0) {
            check(false, "no quoted include in " + file.string() + ": " + line);
        }
    }
}

// True if `text` defines OperatorConsole or names OperatorAuthority::grant.
bool defines_operator_console(const std::string& text)
{
    for (std::size_t pos = text.find("class OperatorConsole"); pos != std::string::npos;
         pos = text.find("class OperatorConsole", pos + 1)) {
        const std::size_t after = pos + std::string_view{"class OperatorConsole"}.size();
        if (after >= text.size() || text[after] != ';') {
            return true;
        }
    }
    return text.find("OperatorConsole::") != std::string::npos ||
           text.find("struct OperatorConsole") != std::string::npos ||
           text.find("OperatorAuthority::grant") != std::string::npos;
}

void test_source_scan(const std::filesystem::path& root)
{
    std::vector<std::filesystem::path> files;
    for (const auto& dir :
         {root / "include" / "trading_platform" / "kill_switch", root / "src" / "kill_switch"}) {
        std::error_code ec;
        check(std::filesystem::is_directory(dir, ec), "directory exists: " + dir.string());
        for (const auto& f : sources_under(dir)) {
            files.push_back(f);
        }
    }
    check(files.size() == 2, "kill-switch header and source scanned");
    for (const auto& file : files) {
        scan_kill_switch_file(file);
    }

    // Human-only re-enable: no production file defines the operator-control
    // plane or calls grant(), except the TPLAT-064 offline operator console
    // (Gate 0 ruling C2): its header and source, and nothing else.
    const std::filesystem::path console_files[] = {
        root / "include" / "trading_platform" / "runner" / "operator_console.hpp",
        root / "src" / "platform_runner" / "operator_console.cpp"};
    std::size_t scanned = 0;
    std::size_t console_definitions = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        for (const auto& file : sources_under(dir)) {
            std::error_code eq;
            if (std::filesystem::equivalent(file, console_files[0], eq) ||
                std::filesystem::equivalent(file, console_files[1], eq)) {
                console_definitions += defines_operator_console(read_text(file)) ? 1u : 0u;
                continue;
            }
            ++scanned;
            check(!defines_operator_console(read_text(file)),
                  "no OperatorConsole definition in " + file.string());
        }
    }
    check(scanned > 20, "production sources scanned for OperatorConsole");
    check(console_definitions == 2u,
          "the operator console header defines it and its source calls grant()");

    // Positive controls.
    check(defines_operator_console("class OperatorConsole {};") &&
              defines_operator_console("class OperatorConsole final {};") &&
              defines_operator_console("x = OperatorAuthority::grant(id);") &&
              !defines_operator_console("class OperatorConsole;"),
          "OperatorConsole scan detects definitions (positive control)");
    check(defines_operator_console(read_text(root / "tests" / "test_kill_switch.cpp")),
          "OperatorConsole scan detects this test's stand-in (positive control)");
    check(!banned_tokens_in(read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp"))
               .empty(),
          "scan detects file I/O in the file adapter (positive control)");
    check(!banned_tokens_in("std::atomic<bool> x; std::thread t;").empty() &&
              !banned_tokens_in("int x = rand();").empty(),
          "scan detects threads and randomness (positive control)");
    check(read_text(root / "src" / "rms" / "risk_engine.cpp").find("ExecutionRequestIssuer") !=
              std::string::npos,
          "scan detects request tokens in rms (positive control)");
}

// ---------------------------------------------------------------------------
// Single caller of ExecutionPort::submit() (ADR-0003 D9(b))
// ---------------------------------------------------------------------------

// The code of a C++ source: comments and the contents of string and character
// literals removed, then all whitespace dropped.
std::string code_only(const std::string& text)
{
    std::string out;
    out.reserve(text.size());
    enum class Mode { CODE, LINE_COMMENT, BLOCK_COMMENT, STRING, CHAR } mode = Mode::CODE;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : '\0';
        switch (mode) {
        case Mode::CODE:
            if (c == '/' && next == '/') {
                mode = Mode::LINE_COMMENT;
                ++i;
            } else if (c == '/' && next == '*') {
                mode = Mode::BLOCK_COMMENT;
                ++i;
            } else if (c == '"') {
                mode = Mode::STRING;
                out.push_back(c);
            } else if (c == '\'') {
                mode = Mode::CHAR;
                out.push_back(c);
            } else if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
                out.push_back(c);
            }
            break;
        case Mode::LINE_COMMENT:
            if (c == '\n') {
                mode = Mode::CODE;
            }
            break;
        case Mode::BLOCK_COMMENT:
            if (c == '*' && next == '/') {
                mode = Mode::CODE;
                ++i;
            }
            break;
        case Mode::STRING:
        case Mode::CHAR:
            if (c == '\\') {
                ++i;
            } else if (c == (mode == Mode::STRING ? '"' : '\'')) {
                mode = Mode::CODE;
                out.push_back(c);
            }
            break;
        }
    }
    return out;
}

// Calls of a member named submit: `.submit(` or `->submit(` in the code.
std::size_t submit_calls_in(const std::string& code)
{
    std::size_t n = 0;
    for (const std::string_view token :
         {std::string_view{".submit("}, std::string_view{"->submit("}}) {
        for (std::size_t pos = code.find(token); pos != std::string::npos;
             pos = code.find(token, pos + 1)) {
            ++n;
        }
    }
    return n;
}

void test_single_caller(const std::filesystem::path& root)
{
    const std::filesystem::path gate = root / "src" / "kill_switch" / "kill_switch.cpp";
    // The synthetic XTS v2 sandbox (TPLAT-054; test-only target xts_sandbox)
    // is an execution port: its own submit() forwards the gate's call to the
    // simulated matcher it owns. That one forwarding call is counted
    // separately and must stay inside SyntheticXtsV2::submit().
    const std::filesystem::path sandbox = root / "src" / "xts_sandbox" / "synthetic_xts_v2.cpp";
    std::size_t scanned = 0;
    std::size_t total = 0;
    std::size_t in_gate = 0;
    std::size_t in_sandbox = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        for (const auto& file : sources_under(dir)) {
            ++scanned;
            const std::size_t calls = submit_calls_in(code_only(read_text(file)));
            total += calls;
            if (std::filesystem::equivalent(file, gate)) {
                in_gate = calls;
            } else if (std::filesystem::equivalent(file, sandbox)) {
                in_sandbox = calls;
            } else {
                check(calls == 0u,
                      "no ExecutionPort::submit() call outside the send gate: " + file.string());
            }
        }
    }
    check(scanned > 20, "production sources scanned for submit() calls");
    check(in_gate == 1u && in_sandbox == 1u && total == 2u,
          "exactly one production submit() call, in the send gate, plus the XTS sandbox's "
          "forwarding call (got " +
              std::to_string(total) + ")");
    {
        // The sandbox's call forwards to its own matcher, inside its submit().
        const std::string code = code_only(read_text(sandbox));
        const std::size_t body = code.find("SyntheticXtsV2::submit(");
        const std::size_t call = code.find("matcher_.submit(request)");
        const std::size_t next = code.find("SyntheticXtsV2::", body + 1);
        check(body != std::string::npos && call != std::string::npos && body < call && call < next,
              "the XTS sandbox's only submit() call forwards to its matcher inside its submit()");
        const std::string seeded = code + "\nvoid g(P& p, const R& r) { (void)p.submit(r); }\n";
        check(submit_calls_in(seeded) == 2u,
              "scan detects a seeded second call in the sandbox's file (positive control)");
    }

    // Positive and negative controls of the scanner.
    check(submit_calls_in(code_only("port.submit(request);")) == 1u &&
              submit_calls_in(code_only("port_ -> submit ( request );")) == 1u &&
              submit_calls_in(code_only("a.submit(x); b->submit(y);")) == 2u,
          "scan detects submit() calls, also with spaces (positive control)");
    check(submit_calls_in(code_only("// port.submit(request);\n")) == 0u &&
              submit_calls_in(code_only("/* port->submit(r) */ int x;")) == 0u &&
              submit_calls_in(code_only("const char* s = \"port.submit(r)\";")) == 0u &&
              submit_calls_in(code_only("std::optional<E> submit(const R& r) override;")) == 0u &&
              submit_calls_in(code_only("auto e = Matcher::submit(r);")) == 0u,
          "scan ignores comments, strings, declarations, and qualified names (negative control)");
    check(submit_calls_in(code_only(read_text(root / "tests" / "test_kill_switch.cpp"))) > 0u,
          "scan detects the submit() calls of this test (positive control)");
    std::string seeded = read_text(gate);
    seeded += "\nvoid f(trading_platform::execution::ExecutionPort& p, const R& r) { "
              "(void)p.submit(r); }\n";
    check(submit_calls_in(code_only(seeded)) == 2u,
          "scan detects a seeded second call in the gate's file (positive control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: kill_switch_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_create_and_initial_state();
    test_activation_matrix();
    test_undefined_cause_and_operator_inputs();
    test_working_orders_and_cancels();
    test_reset_rules();
    test_reset_success();
    test_record_encoding();
    test_transition_encoding();
    test_inv13_property();
    scenario_operator_command();
    scenario_stale_data();
    scenario_execution_disconnect();
    scenario_audit_failure();
    scenario_time_error();
    scenario_backward_clock_activation();
    scenario_config_mismatch();
    scenario_reconciliation(true);
    scenario_reconciliation(false);
    scenario_loss_breach();
    scenario_no_automated_reenable();
    scenario_two_step_recovery();
    scenario_order_state_unknown();
    scenario_invalid_order_transition();
    scenario_restart();
    test_epoch_rules();
    test_send_matrix();
    test_send_trip_timing();
    test_send_failures();
    test_in_flight();
    test_blocked_encoding();
    scenario_send_gate();
    test_coverage(root);
    test_source_scan(root);
    test_single_caller(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("kill_switch_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
