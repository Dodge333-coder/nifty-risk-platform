// Tests for the production orchestration engine (TPLAT-053; ADR-0003 D1-D8):
// the venue fill identifier on domain::OrderEvent; the ORDER_EVENT,
// ORDER_STATE_TRANSITION / INVALID_TRANSITION, and DUPLICATE_SUPPRESSED
// payloads; the checksummed OrchestrationConfig; fill de-duplication; the
// engine end to end with the real RMS, kill switch, simulated matcher, trading
// state machine, and reconciliation engine (sends, blocks, expiries, fills,
// duplicates, fills without an identifier, capacity, send and cancel
// timeouts at +/-1 ns, every query answer, kill-switch trips with orders in
// flight, unknown orders, disconnect, restart, clock regression, and a
// journal failure at every write); the TPLAT-031 unknown-state policy U1-U5
// as acceptance tests against the engine (ADR-0003 D8); rebuild from the
// journal and restore; determinism; the TPLAT-079 execution circuit breaker
// (finding F2: trip at exactly N consecutive adapter faults, fail-closed
// refusal before the gate, the halt through the kill switch and its
// TRADING_HALTED alert, the operator-only reset after the cool-off, clock
// jumps, and determinism); the TPLAT-080 rejected-cancel handling (finding
// F3: the query after a rejected cancel, the fill that settles it instead,
// unusable answers and the timeout they leave, the quantity check, the
// kill-switch resend, and fills across a disconnect); the TPLAT-081 venue
// rate limiter and cancel budget (Q03: the sliding window at +/-1 ns, sends
// refused before the gate without a halt, cancels never refused, deferred
// queries, and the automatic kill-switch cancel pass); and source scans.
// Self-contained and offline; no external test framework.
//
// Usage: orchestration_test <repository root>
// The repository root is used only to scan the orchestration sources. Time
// comes only from a ManualClock; there are no threads and no network. All
// orders, scripts, configs, and identifiers are synthetic and built in
// memory; the test writes no files. Checks are runtime code and are
// unaffected by NDEBUG (ADR-0002 decision 7).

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
#include <trading_platform/observability/observability.hpp>
#include <trading_platform/orchestration/orchestration.hpp>
#include <trading_platform/reconciliation/reconciliation_engine.hpp>
#include <trading_platform/rms/risk_config.hpp>
#include <trading_platform/rms/risk_engine.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace a = trading_platform::audit;
namespace ad = trading_platform::adapters;
namespace d = trading_platform::domain;
namespace ex = trading_platform::execution;
namespace ks = trading_platform::kill_switch;
namespace o = trading_platform::orchestration;
namespace obs = trading_platform::observability;
namespace r = trading_platform::rms;
namespace rc = trading_platform::reconciliation;

// ---------------------------------------------------------------------------
// Stand-in for the operator-control plane
// ---------------------------------------------------------------------------

// Every engine halt sets the kill-switch latch (TPLAT-068), so recovery needs
// the operator's latch reset first. No production file the test links defines
// OperatorConsole; this test plays the operator-control plane, the only code
// that may create an OperatorAuthority (as kill_switch_test does).
namespace trading_platform::kill_switch {

class OperatorConsole {
  public:
    static std::optional<OperatorAuthority> authorize(domain::OperatorId id) noexcept
    {
        return OperatorAuthority::grant(id);
    }
};

}  // namespace trading_platform::kill_switch

namespace {

using AT = d::AuditEventType;
using E = ex::ExecutionError;
using S = d::OrderState;
using State = d::ReachableTradingState;
using T = d::OrderEventType;
using TE = d::OrderTransitionEvent;
using TrE = d::TradingEvent;
using Cause = d::FailClosedCause;
using Outcome = d::TransitionOutcome;
using Code = d::RejectionCode;
using QF = ad::QueryFault;
using Status = o::SendRequestStatus;
using Bytes = std::vector<std::uint8_t>;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Journaled numeric values are fixed; nothing existing moved.
static_assert(static_cast<int>(AT::BLOCKED_BY_KILL_SWITCH) == 16);
static_assert(static_cast<int>(AT::DUPLICATE_SUPPRESSED) == 17);
static_assert(a::is_defined(AT::DUPLICATE_SUPPRESSED));
static_assert(!a::is_defined(static_cast<AT>(19)));
static_assert(a::order_event_record_format_version == 1);
static_assert(a::order_transition_format_version == 1);
static_assert(a::order_transition_payload_bytes == 51);
static_assert(a::duplicate_suppressed_format_version == 1);
static_assert(o::orchestration_config_format_version == 1);
static_assert(static_cast<int>(o::QueryStatus::FOUND) == 0 &&
              static_cast<int>(o::QueryStatus::NOT_FOUND) == 1 &&
              static_cast<int>(o::QueryStatus::UNAVAILABLE) == 2);
static_assert(static_cast<int>(o::FillDisposition::NOT_A_FILL) == 0 &&
              static_cast<int>(o::FillDisposition::APPLY) == 1 &&
              static_cast<int>(o::FillDisposition::DUPLICATE) == 2 &&
              static_cast<int>(o::FillDisposition::MISSING_ID) == 3 &&
              static_cast<int>(o::FillDisposition::CAPACITY_EXCEEDED) == 4 &&
              static_cast<int>(o::FillDisposition::RESOURCE_EXHAUSTED) == 5 &&
              static_cast<int>(o::FillDisposition::CONFLICT) == 6);
static_assert(static_cast<int>(Status::SENT) == 0 && static_cast<int>(Status::BLOCKED) == 1 &&
              static_cast<int>(Status::APPROVAL_EXPIRED) == 2 &&
              static_cast<int>(Status::NOT_SENT) == 3 &&
              static_cast<int>(Status::DUPLICATE_ORDER) == 4 &&
              static_cast<int>(Status::ENGINE_UNAVAILABLE) == 5 &&
              static_cast<int>(Status::CIRCUIT_OPEN) == 6 &&
              static_cast<int>(Status::RATE_LIMITED) == 7 &&
              static_cast<int>(Status::CANCEL_BUDGET_EXHAUSTED) == 8);
static_assert(o::query_status_count == 3 && o::fill_disposition_count == 7 &&
              o::send_request_status_count == 9 && o::config_error_count == 5 &&
              o::rebuild_error_count == 7 && o::order_call_error_count == 5);
static_assert(o::to_string(static_cast<o::QueryStatus>(3)) == "INVALID");
static_assert(o::to_string(o::FillDisposition::CONFLICT) == "CONFLICT");
static_assert(o::to_string(static_cast<o::FillDisposition>(7)) == "INVALID");
static_assert(o::to_string(Status::CIRCUIT_OPEN) == "CIRCUIT_OPEN");
static_assert(o::to_string(Status::RATE_LIMITED) == "RATE_LIMITED");
static_assert(o::to_string(Status::CANCEL_BUDGET_EXHAUSTED) == "CANCEL_BUDGET_EXHAUSTED");
static_assert(o::to_string(static_cast<Status>(9)) == "INVALID");
// Rate limiter values (TPLAT-081): reported, so fixed.
static_assert(static_cast<int>(o::ThrottleReason::ORDER_RATE) == 0 &&
              static_cast<int>(o::ThrottleReason::CANCEL_BUDGET) == 1);
static_assert(o::throttle_reason_count == 2);
static_assert(o::to_string(o::ThrottleReason::ORDER_RATE) == "ORDER_RATE");
static_assert(o::to_string(o::ThrottleReason::CANCEL_BUDGET) == "CANCEL_BUDGET");
static_assert(o::to_string(static_cast<o::ThrottleReason>(2)) == "INVALID");

// Circuit breaker values (TPLAT-079): reported, so fixed.
static_assert(static_cast<int>(o::BreakerFault::PORT_ERROR) == 0 &&
              static_cast<int>(o::BreakerFault::QUERY_UNAVAILABLE) == 1 &&
              static_cast<int>(o::BreakerFault::QUERY_NOT_FOUND) == 2 &&
              static_cast<int>(o::BreakerFault::DISCONNECT) == 3 &&
              static_cast<int>(o::BreakerFault::ADAPTER_RESTART) == 4);
static_assert(static_cast<int>(o::BreakerState::CLOSED) == 0 &&
              static_cast<int>(o::BreakerState::OPEN) == 1);
static_assert(static_cast<int>(o::BreakerError::NOT_OPEN) == 0 &&
              static_cast<int>(o::BreakerError::COOL_OFF_ACTIVE) == 1 &&
              static_cast<int>(o::BreakerError::CLOCK_UNRELIABLE) == 2);
static_assert(o::breaker_fault_count == 5 && o::breaker_state_count == 2 &&
              o::breaker_error_count == 3 && o::example_failure_threshold == 3);
static_assert(o::to_string(static_cast<o::BreakerFault>(5)) == "INVALID");
static_assert(o::to_string(static_cast<o::BreakerState>(2)) == "INVALID");
static_assert(o::to_string(static_cast<o::BreakerError>(3)) == "INVALID");
// Only the four errors about the caller's own request are not adapter
// faults; an undefined value is one (fail closed).
static_assert(o::is_adapter_fault(E::VENUE_UNREACHABLE) && o::is_adapter_fault(E::ADAPTER_FAILED));
static_assert(!o::is_adapter_fault(E::REQUEST_EXPIRED) &&
              !o::is_adapter_fault(E::DUPLICATE_CLIENT_ORDER_ID) &&
              !o::is_adapter_fault(E::UNKNOWN_ORDER) && !o::is_adapter_fault(E::DUPLICATE_CANCEL));
static_assert(o::is_adapter_fault(static_cast<E>(ex::execution_error_count)));
static_assert(o::to_string(static_cast<o::ConfigError>(5)) == "INVALID");
static_assert(o::to_string(static_cast<o::RebuildError>(7)) == "INVALID");
static_assert(o::to_string(static_cast<o::OrderCallError>(5)) == "INVALID");

// The venue fill identifier is a bounded string, like the external order ID.
static_assert(d::VenueFillId::capacity == 64);
static_assert(!std::is_default_constructible_v<d::VenueFillId>);

// One engine per wiring: no default, no copies; moves only on creation.
static_assert(!std::is_default_constructible_v<o::OrchestrationEngine>);
static_assert(!std::is_copy_constructible_v<o::OrchestrationEngine>);
static_assert(!std::is_copy_assignable_v<o::OrchestrationEngine>);
static_assert(!std::is_move_assignable_v<o::OrchestrationEngine>);
static_assert(std::is_nothrow_move_constructible_v<o::OrchestrationEngine>);
static_assert(std::is_abstract_v<o::OrderQueryPort>);
static_assert(!std::is_default_constructible_v<o::FillDeduplicator>);
// One breaker per engine: no default, no copies (TPLAT-079).
static_assert(!std::is_default_constructible_v<o::ExecutionCircuitBreaker>);
static_assert(!std::is_copy_constructible_v<o::ExecutionCircuitBreaker>);
static_assert(!std::is_copy_assignable_v<o::ExecutionCircuitBreaker>);
static_assert(std::is_nothrow_move_constructible_v<o::ExecutionCircuitBreaker>);
// One limiter per engine: no default, no copies (TPLAT-081).
static_assert(!std::is_default_constructible_v<o::VenueRateLimiter>);
static_assert(!std::is_copy_constructible_v<o::VenueRateLimiter>);
static_assert(!std::is_copy_assignable_v<o::VenueRateLimiter>);
static_assert(std::is_nothrow_move_constructible_v<o::VenueRateLimiter>);

// Failures are values: every public call is noexcept.
static_assert(noexcept(std::declval<o::OrchestrationEngine&>().poll()));
static_assert(noexcept(std::declval<o::OrchestrationEngine&>().send_request(
    std::declval<const d::ExecutionRequest&>())));
static_assert(noexcept(std::declval<o::OrchestrationEngine&>().request_cancel(d::OrderId{1})));
static_assert(noexcept(std::declval<o::OrchestrationEngine&>().apply_cancel_summary(
    std::declval<const ks::CancelSummary&>())));
static_assert(noexcept(std::declval<o::OrchestrationEngine&>().request_kill_switch_cancels()));
static_assert(noexcept(std::declval<o::OrchestrationEngine&>().on_disconnect()));
static_assert(noexcept(std::declval<o::OrchestrationEngine&>().on_adapter_restart()));
static_assert(noexcept(std::declval<o::OrchestrationEngine&>().apply_authoritative(
    d::OrderId{1}, std::declval<const d::OrderInput&>())));
static_assert(noexcept(o::rebuild_from_journal(std::span<const a::JournalRecord>{},
                                               d::ProducerId{1}, 1u)));
static_assert(noexcept(o::config_checksum(std::declval<const o::OrchestrationConfig&>())));
static_assert(
    noexcept(std::declval<o::FillDeduplicator&>().admit(std::declval<const d::OrderEvent&>())));
static_assert(noexcept(o::ExecutionCircuitBreaker::create(
    std::declval<const o::CircuitBreakerConfig&>(), std::declval<const d::Clock&>())));
static_assert(noexcept(std::declval<o::ExecutionCircuitBreaker&>().record_fault(
    o::BreakerFault::PORT_ERROR, d::Timestamp{0}, E::VENUE_UNREACHABLE)));
static_assert(noexcept(std::declval<o::ExecutionCircuitBreaker&>().record_success()));
static_assert(noexcept(std::declval<o::ExecutionCircuitBreaker&>().reset(
    std::declval<const ks::OperatorAuthority&>())));
static_assert(noexcept(o::VenueRateLimiter::create(std::declval<const o::RateLimitConfig&>())));
static_assert(noexcept(std::declval<o::VenueRateLimiter&>().check_send(d::Timestamp{0})));
static_assert(noexcept(std::declval<o::VenueRateLimiter&>().record_order_calls(d::Timestamp{0},
                                                                               1u)));
static_assert(noexcept(std::declval<o::VenueRateLimiter&>().record_cancels_taken(1u)));
static_assert(noexcept(std::declval<o::VenueRateLimiter&>().try_query(d::Timestamp{0})));

// Nothing but an RMS-issued ExecutionRequest can be sent (negative compile
// checks; TPLAT-030 makes the request impossible to forge).
template <typename Arg>
concept sendable =
    requires(o::OrchestrationEngine& engine, const Arg& arg) { engine.send_request(arg); };
static_assert(sendable<d::ExecutionRequest>);
static_assert(!sendable<d::OrderIntent>);
static_assert(!sendable<d::OrderTerms>);
static_assert(!sendable<d::RiskDecision>);
static_assert(!sendable<d::OrderId>);
// Only order IDs are cancelled; only order inputs are authoritative.
template <typename Arg>
concept cancellable =
    requires(o::OrchestrationEngine& engine, const Arg& arg) { engine.request_cancel(arg); };
static_assert(cancellable<d::OrderId>);
static_assert(!cancellable<std::uint64_t>);
static_assert(!cancellable<d::IntentId>);
// Only an OperatorAuthority (the operator-control plane's passkey) closes an
// open breaker: an operator ID alone does not (TPLAT-079).
template <typename Arg>
concept breaker_resettable =
    requires(o::ExecutionCircuitBreaker& breaker, const Arg& arg) { breaker.reset(arg); };
static_assert(breaker_resettable<ks::OperatorAuthority>);
static_assert(!breaker_resettable<d::OperatorId>);
static_assert(!breaker_resettable<std::uint64_t>);

// ---------------------------------------------------------------------------
// Minimal test harness
// ---------------------------------------------------------------------------

int g_failures = 0;
int g_checks = 0;
bool g_quiet = false;  // Set while a fault is injected on purpose.

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        if (g_quiet) {
            return;
        }
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
    }
}

std::string name(S s) { return std::string{d::to_string(s)}; }
std::string name(Status s) { return std::string{o::to_string(s)}; }

// ---------------------------------------------------------------------------
// Fixtures (synthetic data only; no real limits, accounts, or venues)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_time = 1'700'000'000'000'000'000;
constexpr std::int64_t sec = 1'000'000'000;
constexpr std::int64_t ms = 1'000'000;
constexpr std::int64_t price_units = 1'000'000;  // 100.0000
constexpr std::int64_t order_qty = 10;

// Synthetic orchestration windows (Q03/Q06 unconfirmed).
constexpr std::int64_t send_window = 20 * ms;
constexpr std::int64_t cancel_window = 25 * ms;  // Distinct from the send window.
constexpr std::int64_t answer_max_age = 5 * ms;
constexpr std::int64_t not_found_window = 50 * ms;
constexpr std::int64_t backoff = 10 * ms;
constexpr std::uint32_t max_attempts = 4;
constexpr std::uint32_t fill_capacity = 8;

constexpr d::ProducerId orchestration_source{53};
constexpr d::ProducerId kill_switch_source{40};
constexpr d::ProducerId platform_source{501};
constexpr d::ProducerId venue_source{502};
constexpr d::OperatorId operator_id{31};
constexpr d::InstrumentId inst_a{101};
constexpr d::InstrumentId inst_b{102};

d::Timestamp at(std::int64_t offset) { return d::Timestamp{base_time + offset}; }

d::Price px(std::int64_t units) { return d::Price::from_units(units); }

d::Money no_money() { return d::Money::from_units(0); }

d::ContractHeader header(std::uint64_t n, d::Timestamp when,
                         d::ProducerId producer = d::ProducerId{900})
{
    return d::ContractHeader::create(d::ContractId{n}, producer, d::SequenceNumber{n}, when)
        .value();
}

d::VenueFillId fid(std::string_view text) { return *d::VenueFillId::create(text); }

r::RiskConfig risk_config()
{
    r::RiskConfig c;
    c.version = d::ConfigVersion::create("RISK-ORCH-1");
    c.schema_version = r::risk_config_schema_version;
    c.mode = State::PAPER;
    c.effective_from = d::Timestamp{base_time - 3'600 * sec};
    c.change_record_id = r::ChangeRecordId::create("CR-ORCH-1");
    c.allowed_modes = std::vector<State>{State::PAPER, State::SHADOW};
    c.allowed_instruments = std::vector<d::InstrumentId>{inst_a, inst_b};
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

o::OrchestrationConfig test_config(std::uint32_t capacity = fill_capacity)
{
    return o::OrchestrationConfig{*d::ConfigVersion::create("ORCH-TEST-1"),
                                  d::Duration{send_window},
                                  d::Duration{cancel_window},
                                  d::Duration{answer_max_age},
                                  d::Duration{not_found_window},
                                  d::Duration{backoff},
                                  max_attempts,
                                  capacity};
}

d::ConfigRecord approved(const o::OrchestrationConfig& c)
{
    return d::ConfigRecord{c.version, o::config_checksum(c)};
}

// Synthetic breaker values (TPLAT-079; no venue fault rate is confirmed).
constexpr std::uint32_t breaker_threshold = o::example_failure_threshold;
constexpr std::int64_t cool_off = 1 * sec;

o::CircuitBreakerConfig breaker_config(std::uint32_t threshold = breaker_threshold,
                                       std::int64_t min_open = cool_off)
{
    return o::CircuitBreakerConfig{threshold, d::Duration{min_open}};
}

// The operator's breaker reset (the test plays the operator-control plane).
std::optional<o::BreakerError> reset_breaker(o::ExecutionCircuitBreaker& breaker,
                                             d::OperatorId id = operator_id)
{
    const auto authority = ks::OperatorConsole::authorize(id);
    check(authority.has_value(), "breaker: operator authority granted");
    if (!authority) {
        std::abort();
    }
    return breaker.reset(*authority);
}

// Synthetic rate limits (TPLAT-081). R-XTS-I documents 10 order calls and 1
// order-book query per second; whether they apply per account, application,
// or IP is open (Q03), and the exchange's order-to-trade threshold is
// unconfirmed (Q11, Q14), so no venue value is used here.
constexpr std::int64_t rate_window = 100 * ms;
constexpr std::int64_t retry_backoff = 10 * ms;

o::RateLimitConfig rate_config(std::uint32_t max_order_calls = 3, std::uint32_t headroom = 1,
                               std::uint32_t max_queries = 10, std::uint32_t budget = 100,
                               std::int64_t window = rate_window,
                               std::int64_t cancel_backoff = retry_backoff)
{
    return o::RateLimitConfig{d::Duration{window}, max_order_calls, headroom,
                              max_queries,         budget,          d::Duration{cancel_backoff}};
}

o::VenueRateLimiter make_limiter(const o::RateLimitConfig& config)
{
    auto made = o::VenueRateLimiter::create(config);
    if (!made) {
        check(false, "limiter: created");
        std::abort();
    }
    return std::move(*made);
}

ad::ScriptedEvent sig(std::int64_t delay, T type)
{
    return ad::ScriptedEvent::signal(d::Duration{delay}, type);
}

ad::ScriptedEvent fill(std::int64_t delay, T type, std::int64_t quantity)
{
    return ad::ScriptedEvent::fill(d::Duration{delay}, type, d::Quantity{quantity},
                                   px(price_units));
}

ad::OrderScript script_of(std::vector<ad::ScriptedEvent> on_submit,
                          std::optional<std::vector<ad::ScriptedEvent>> on_cancel = std::nullopt,
                          ad::SubmitFate fate = ad::SubmitFate::DELIVERED)
{
    return ad::OrderScript{std::move(on_submit), std::move(on_cancel), fate};
}

ad::OrderScript adversarial(ad::OrderScript script)
{
    script.adversarial = true;
    return script;
}

std::vector<ad::ScriptedEvent> confirm_cancel()
{
    return std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_CONFIRMED)};
}

d::OrderTerms terms_of(d::InstrumentId instrument, d::Side side, std::int64_t quantity)
{
    return d::OrderTerms::create(instrument, d::StrategyId{5}, side, d::Quantity{quantity},
                                 d::OrderType::LIMIT, px(price_units), d::TimeInForce::DAY)
        .value();
}

d::PositionSnapshot pos(d::InstrumentId instrument, std::int64_t net, d::PositionSource source,
                        d::Timestamp as_of)
{
    return d::PositionSnapshot::create(header(3, as_of), instrument, source, d::Quantity{net}, 0u,
                                       no_money(), no_money(), as_of)
        .value();
}

bool is_match(const rc::ReconciliationOutcome& outcome)
{
    return outcome.has_value() && outcome.result().status() == d::ReconciliationStatus::MATCH;
}

bool has_code(const r::RiskEvaluationResult& res, Code code)
{
    if (!res.decision.has_value()) {
        return false;
    }
    const auto& codes = res.decision->secondary_codes();
    return res.decision->primary_code() == code ||
           std::find(codes.begin(), codes.end(), code) != codes.end();
}

bool rejected(const r::RiskEvaluationResult& res)
{
    return res.status == r::EvaluationStatus::REJECTED && !res.request.has_value();
}

// ---------------------------------------------------------------------------
// Test doubles
// ---------------------------------------------------------------------------

// Wraps the journal and fails the Nth append (counting from 1) with a write
// failure; the journal then halts, as every writer does.
class FaultJournal final : public a::JournalWriter {
  public:
    explicit FaultJournal(a::MemoryJournal& inner) noexcept : inner_{&inner} {}

    [[nodiscard]] a::JournalResult<a::JournalRecord>
    append(const a::JournalEntry& entry) noexcept override
    {
        ++appends_;
        if (fail_at_ && appends_ == *fail_at_) {
            inner_->fail_next_append(a::MemoryFault::WRITE_FAILED);
        }
        return inner_->append(entry);
    }
    [[nodiscard]] bool halted() const noexcept override { return inner_->halted(); }
    [[nodiscard]] a::JournalHead head() const noexcept override { return inner_->head(); }

    void fail_at(std::uint64_t n) noexcept { fail_at_ = n; }
    std::uint64_t appends() const noexcept { return appends_; }

  private:
    a::MemoryJournal* inner_;
    std::uint64_t appends_ = 0;
    std::optional<std::uint64_t> fail_at_;
};

// The port in front of the matcher: counts sends and cancels, gives every
// fill a deterministic venue fill identifier (from the event's producer and
// event ID, so a redelivery, identical in every field, carries the same one),
// can leave out the identifier for chosen orders, and can deliver extra
// events with the next batch.
class VenuePort final : public ex::ExecutionPort {
  public:
    void wrap(ex::ExecutionPort& inner) noexcept { inner_ = &inner; }

    [[nodiscard]] std::optional<E> submit(const d::ExecutionRequest& request) noexcept override
    {
        ++submits_;
        return inner_->submit(request);
    }

    [[nodiscard]] std::optional<E> request_cancel(d::OrderId client_order_id) noexcept override
    {
        ++cancels_;
        if (take_cancels_) {
            return std::nullopt;  // Taken here; the matcher never sees it.
        }
        return inner_->request_cancel(client_order_id);
    }

    [[nodiscard]] ex::EventBatch advance_to(d::Timestamp now) noexcept override
    {
        if (fail_next_) {
            const E error = *fail_next_;
            fail_next_.reset();
            return error;
        }
        ex::EventBatch inner = inner_->advance_to(now);
        if (!inner.has_value()) {
            return inner;
        }
        std::vector<d::OrderEvent> out;
        for (const d::OrderEvent& e : inner.events()) {
            if (!d::is_fill(e.type()) || strip_.contains(e.client_order_id().value())) {
                out.push_back(e);
                continue;
            }
            const std::string id = "F" + std::to_string(e.header().producer().value()) + "-" +
                                   std::to_string(e.header().id().value());
            out.push_back(d::OrderEvent::create(e.header(), e.client_order_id(),
                                                e.external_order_id(), e.type(), e.fill_quantity(),
                                                e.fill_price(), e.event_time(), fid(id))
                              .value());
        }
        for (const d::OrderEvent& e : extra_) {
            out.push_back(e);
        }
        extra_.clear();
        delivered_.insert(delivered_.end(), out.begin(), out.end());
        return out;
    }

    void strip_fill_ids(std::uint64_t client_order_id) { strip_.insert(client_order_id); }
    void deliver(const d::OrderEvent& e) { extra_.push_back(e); }
    void fail_next_advance(E error) { fail_next_ = error; }
    // From now on, every cancel is taken by the port itself (TPLAT-080: a
    // second cancel of an order, which the matcher refuses).
    void take_cancels() noexcept { take_cancels_ = true; }

    std::uint64_t submits() const noexcept { return submits_; }
    std::uint64_t cancels() const noexcept { return cancels_; }
    // Every event returned so far, as returned.
    const std::vector<d::OrderEvent>& delivered() const noexcept { return delivered_; }

  private:
    ex::ExecutionPort* inner_ = nullptr;
    std::vector<d::OrderEvent> delivered_;
    std::set<std::uint64_t> strip_;
    std::vector<d::OrderEvent> extra_;
    std::optional<E> fail_next_;
    std::uint64_t submits_ = 0;
    std::uint64_t cancels_ = 0;
    bool take_cancels_ = false;
};

// The authoritative query, answered by the matcher (TPLAT-031 query faults
// included), unless answers were queued for the order: those come first.
class VenueQueries final : public o::OrderQueryPort {
  public:
    VenueQueries(ad::SimulatedMatcher& matcher, const d::Clock& clock) noexcept
        : matcher_{&matcher}, clock_{&clock}
    {
    }

    [[nodiscard]] o::OrderQueryAnswer query_order(d::OrderId id) noexcept override
    {
        ++calls_;
        auto& queued = queued_[id.value()];
        if (!queued.empty()) {
            const o::OrderQueryAnswer answer = queued.front();
            queued.pop_front();
            return answer;
        }
        const auto answer = matcher_->query_order(id);
        const auto* got = std::get_if<ad::OrderQueryAnswer>(&answer);
        if (got == nullptr || got->status == ad::QueryStatus::UNAVAILABLE) {
            return o::OrderQueryAnswer{o::QueryStatus::UNAVAILABLE, clock_->now(), std::nullopt,
                                       d::Quantity{0}};
        }
        if (got->status == ad::QueryStatus::NOT_FOUND || !got->order) {
            return o::OrderQueryAnswer{o::QueryStatus::NOT_FOUND, got->as_of, std::nullopt,
                                       d::Quantity{0}};
        }
        return o::OrderQueryAnswer{o::QueryStatus::FOUND, got->as_of, got->order->state,
                                   got->order->filled};
    }

    void queue(std::uint64_t id, o::OrderQueryAnswer answer) { queued_[id].push_back(answer); }
    std::uint64_t calls() const noexcept { return calls_; }

  private:
    ad::SimulatedMatcher* matcher_;
    const d::Clock* clock_;
    std::map<std::uint64_t, std::deque<o::OrderQueryAnswer>> queued_;
    std::uint64_t calls_ = 0;
};

class NullSink final : public ks::SecondarySink {
  public:
    void record_emergency(const ks::EmergencyRecord&) noexcept override { ++records_; }
    std::uint64_t records() const noexcept { return records_; }

  private:
    std::uint64_t records_ = 0;
};

// ---------------------------------------------------------------------------
// Rig: the composition root of a test. The real RMS issues every request;
// the engine sends it through the real kill switch to the simulated matcher.
// ---------------------------------------------------------------------------

class Rig {
  public:
    // With `breaker`, the engine reports to a circuit breaker on the rig's
    // clock (TPLAT-079); with `limiter`, it counts with a rate limiter
    // (TPLAT-081).
    explicit Rig(const o::OrchestrationConfig& config = test_config(),
                 std::optional<o::CircuitBreakerConfig> breaker = std::nullopt,
                 std::optional<o::RateLimitConfig> limiter = std::nullopt)
        : rms_{journal_, clock_, risk_config(), record_of(risk_config()), rms_identity},
          matcher_{ad::SimulatedMatcher::create(clock_, sim_identity)}, queries_{*matcher_, clock_},
          kill_{ks::KillSwitchController::create(journal_, port_, sink_, clock_, kill_switch_source,
                                                 d::KillSwitchEpoch{1})},
          trading_{d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0))},
          recon_{rc::ReconciliationEngine::create(clock_, recon_identity, recon_policy)}
    {
        check(!rms_.config_error().has_value(), "rig: RMS config accepted");
        check(matcher_.has_value() && kill_.has_value() && recon_.has_value(),
              "rig: matcher, kill switch, and reconciliation created");
        port_.wrap(*matcher_);
        bring_up();
        if (breaker) {
            auto created = o::ExecutionCircuitBreaker::create(*breaker, clock_);
            check(created.has_value(), "rig: circuit breaker created");
            if (created) {
                breaker_.emplace(std::move(*created));
            }
        }
        if (limiter) {
            auto created = o::VenueRateLimiter::create(*limiter);
            check(created.has_value(), "rig: rate limiter created");
            if (created) {
                limiter_.emplace(std::move(*created));
            }
        }
        auto engine = o::OrchestrationEngine::create(
            config, approved(config), journal_, port_, queries_, *kill_, trading_, clock_,
            orchestration_source, breaker_ ? &*breaker_ : nullptr, limiter_ ? &*limiter_ : nullptr);
        check(engine.has_value(), "rig: engine created");
        if (engine) {
            engine_.emplace(std::move(*engine));
        }
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    o::OrchestrationEngine& engine() { return *engine_; }
    ad::SimulatedMatcher& matcher() { return *matcher_; }
    VenuePort& port() { return port_; }
    VenueQueries& queries() { return queries_; }
    ks::KillSwitchController& kill() { return *kill_; }
    d::TradingStateMachine& trading() { return trading_; }
    a::MemoryJournal& memory() { return memory_; }
    FaultJournal& journal() { return journal_; }
    d::ManualClock& clock() { return clock_; }
    State trading_state() const { return trading_.reachable_state(); }
    o::ExecutionCircuitBreaker& breaker()
    {
        if (!breaker_) {
            check(false, "rig: built with a circuit breaker");
            std::abort();
        }
        return *breaker_;
    }
    std::optional<o::BreakerError> reset_breaker() { return ::reset_breaker(breaker()); }
    o::VenueRateLimiter& limiter()
    {
        if (!limiter_) {
            check(false, "rig: built with a rate limiter");
            std::abort();
        }
        return *limiter_;
    }

    void set_time(std::int64_t offset) { clock_.set_time(at(offset)); }
    d::Timestamp now() const { return clock_.peek(); }

    // BOOT through RECONCILING, MATCH on empty views, and the human enable.
    void bring_up()
    {
        (void)trading_.apply(d::TradingInput::signal(TrE::CONFIG_LOADED, now()));
        (void)trading_.apply(d::TradingInput::signal(TrE::SELF_TESTS_PASSED, now()));
        (void)trading_.apply(d::TradingInput::signal(TrE::WARMUP_COMPLETE, now()));
        check(is_match(reconcile()), "rig: bring-up MATCH");
        (void)enable();
        check(trading_state() == State::PAPER, "rig: bring-up to PAPER");
    }

    d::TradingTransition enable()
    {
        return trading_.apply(d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id,
                                                            d::GlobalTradingState::PAPER, now()));
    }

    // Recovery step one: the operator's latch reset (journaled; the trading
    // state stays HALTED). nullopt if the kill switch accepted it.
    std::optional<ks::KillSwitchError> reset_latch(d::OperatorId id = operator_id,
                                                   std::string_view reason = "test reset")
    {
        const auto authority = ks::OperatorConsole::authorize(id);
        if (!authority) {
            return ks::KillSwitchError::INVALID_OPERATOR;
        }
        return kill_->reset(*authority, reason, trading_);
    }

    // Recovery step two: OPERATOR_RECOVERY, whose cause is cleared exactly
    // when the latch is clear (the kill switch's input).
    d::TradingTransition recover() { return trading_.apply(kill_->recovery_input(operator_id)); }

    const d::OrderStateMachine& machine(std::uint64_t id) const
    {
        const d::OrderStateMachine* m = engine_->order(d::OrderId{id});
        if (m == nullptr) {
            check(false, "rig: order " + std::to_string(id) + " is held");
            std::abort();
        }
        return *m;
    }
    S state(std::uint64_t id) const { return machine(id).state(); }
    std::int64_t filled(std::uint64_t id) const { return machine(id).cumulative_filled().value(); }

    d::Quantity net_position(d::InstrumentId instrument) const
    {
        std::int64_t net = 0;
        for (const d::OrderId id : engine_->order_ids()) {
            const d::OrderStateMachine& m = machine(id.value());
            if (m.terms().instrument() == instrument) {
                net += m.terms().side() == d::Side::BUY ? m.cumulative_filled().value()
                                                        : -m.cumulative_filled().value();
            }
        }
        return d::Quantity{net};
    }

    // One RMS evaluation with inputs taken from the engine and kill switch.
    r::RiskEvaluationResult evaluate(const d::OrderTerms& terms)
    {
        const d::Timestamp t = now();
        const std::uint64_t intent = next_intent_++;
        const d::InstrumentId instrument = terms.instrument();
        const auto order_intent =
            d::OrderIntent::create(header(intent * 10 + 1, t), d::IntentId{intent}, terms).value();
        const auto market =
            d::MarketState::create(header(intent * 10 + 2, t), instrument, px(price_units), t,
                                   d::Duration{0}, d::MarketValidity{true, true, true})
                .value();
        const auto position =
            d::PositionSnapshot::create(header(intent * 10 + 3, t), instrument,
                                        d::PositionSource::INTERNAL, net_position(instrument), 0u,
                                        no_money(), no_money(), t)
                .value();
        std::int64_t working_buy = 0;
        std::int64_t working_sell = 0;
        std::uint32_t open = 0;
        std::vector<d::OrderId> live;
        for (const d::OrderId id : engine_->order_ids()) {
            const d::OrderStateMachine& m = machine(id.value());
            if (d::is_terminal(m.state()) || m.state() == S::INTENT_RECEIVED) {
                continue;
            }
            ++open;
            live.push_back(id);
            if (m.terms().instrument() == instrument) {
                (m.terms().side() == d::Side::BUY ? working_buy : working_sell) +=
                    m.remaining_quantity().value();
            }
        }
        const r::RiskInputs inputs{
            .intent = order_intent,
            .market = market,
            .position = position,
            .working_buy_quantity = d::Quantity{working_buy},
            .working_sell_quantity = d::Quantity{working_sell},
            .open_order_count = open,
            .unresolved_order_count = engine_->unresolved_count(),
            .live_client_order_ids = std::span<const d::OrderId>{live},
            .gross_exposure = no_money(),
            .net_exposure = no_money(),
            .daily_loss = no_money(),
            .drawdown = no_money(),
            .margin = r::MarginView{*d::Money::parse("1000000"), *d::Money::parse("1000")},
            .kill_switch_active = kill_->is_active(),
            .kill_switch_epoch = kill_->epoch(),
            .execution_health = r::ExecutionHealth::HEALTHY,
            .time_health = d::TimeHealth::RELIABLE,
        };
        return rms_.evaluate_order(inputs, trading_.reachable_state());
    }

    r::RiskEvaluationResult probe(d::InstrumentId instrument, d::Side side, std::int64_t qty)
    {
        return evaluate(terms_of(instrument, side, qty));
    }

    // An approved request for the next client order ID, with its script
    // registered at the matcher.
    std::optional<d::ExecutionRequest> approve(ad::OrderScript script,
                                               d::InstrumentId instrument = inst_a,
                                               d::Side side = d::Side::BUY,
                                               std::int64_t qty = order_qty)
    {
        const std::uint64_t id = next_client_;
        check(!matcher_->script_order(d::OrderId{id}, std::move(script)).has_value(),
              "rig: script for order " + std::to_string(id));
        const auto res = evaluate(terms_of(instrument, side, qty));
        if (res.status != r::EvaluationStatus::APPROVED || !res.request) {
            check(false, "rig: order " + std::to_string(id) + " approved");
            return std::nullopt;
        }
        check(res.request->client_order_id().value() == id,
              "rig: RMS issues the predicted client order ID");
        ++next_client_;
        return *res.request;
    }

    // approve() then send_request(); the send must be accepted.
    std::uint64_t place(ad::OrderScript script, d::InstrumentId instrument = inst_a,
                        d::Side side = d::Side::BUY, std::int64_t qty = order_qty)
    {
        const auto request = approve(std::move(script), instrument, side, qty);
        if (!request) {
            return 0;
        }
        const auto result = engine_->send_request(*request);
        check(result.status == Status::SENT,
              "rig: send of order " + std::to_string(request->client_order_id().value()) +
                  " is SENT, got " + name(result.status));
        return request->client_order_id().value();
    }

    std::optional<E> poll_at(std::int64_t offset)
    {
        set_time(offset);
        return engine_->poll();
    }

    rc::StateView internal() const
    {
        rc::StateView v{platform_source, now(), {}, {}};
        std::set<std::uint64_t> instruments;
        for (const d::OrderId id : engine_->order_ids()) {
            const d::OrderStateMachine& m = machine(id.value());
            v.orders.push_back(rc::OrderRecord{id, m.terms().instrument(), m.terms().side(),
                                               m.ordered_quantity(), m.state(),
                                               m.cumulative_filled()});
            instruments.insert(m.terms().instrument().value());
        }
        for (const std::uint64_t instrument : instruments) {
            v.positions.push_back(pos(d::InstrumentId{instrument},
                                      net_position(d::InstrumentId{instrument}).value(),
                                      d::PositionSource::INTERNAL, now()));
        }
        return v;
    }

    std::optional<rc::StateView> external()
    {
        auto answer = matcher_->query_venue();
        if (std::holds_alternative<E>(answer)) {
            return std::nullopt;
        }
        const ad::VenueView& venue = std::get<ad::VenueView>(answer);
        rc::StateView v{venue_source, venue.as_of, {}, {}};
        for (const ad::VenueOrder& vo : venue.orders) {
            v.orders.push_back(rc::OrderRecord{vo.client_order_id, vo.instrument, vo.side,
                                               vo.ordered, vo.state, vo.filled});
        }
        for (const ad::VenuePosition& p : venue.positions) {
            v.positions.push_back(
                pos(p.instrument, p.net.value(), d::PositionSource::EXTERNAL, venue.as_of));
        }
        return v;
    }

    rc::ReconciliationOutcome reconcile()
    {
        if (!engine_) {
            // Bring-up: nothing is held yet.
            rc::ReconciliationOutcome outcome =
                recon_->reconcile(rc::StateView{platform_source, now(), {}, {}}, external());
            const auto input = rc::trading_input_for(outcome, trading_.reachable_state(), now());
            if (input) {
                (void)trading_.apply(*input);
            }
            return outcome;
        }
        rc::ReconciliationOutcome outcome = recon_->reconcile(internal(), external());
        const auto input = rc::trading_input_for(outcome, trading_.reachable_state(), now());
        if (input) {
            (void)trading_.apply(*input);
        }
        return outcome;
    }

    // Settles unresolved orders from the venue view through the engine
    // (rc::plan_resolutions; ADR-0003 D6).
    std::size_t resolve()
    {
        const auto out = external();
        if (!out) {
            return 0;
        }
        std::size_t applied = 0;
        for (const rc::OrderResolution& p : rc::plan_resolutions(internal(), *out, now())) {
            check(!engine_->apply_authoritative(p.client_order_id, p.input).has_value(),
                  "rig: resolution accepted");
            ++applied;
        }
        return applied;
    }

    // Every journal record so far, verified.
    std::vector<a::JournalRecord> records() const
    {
        auto all = memory_.read_all();
        check(all.has_value(), "rig: journal verifies");
        return all.has_value() ? all.value() : std::vector<a::JournalRecord>{};
    }

  private:
    d::ManualClock clock_{at(0)};
    a::MemoryJournal memory_;
    FaultJournal journal_{memory_};
    r::RiskEngine rms_;
    std::optional<ad::SimulatedMatcher> matcher_;
    VenuePort port_;
    VenueQueries queries_;
    NullSink sink_;
    std::optional<ks::KillSwitchController> kill_;
    d::TradingStateMachine trading_;
    std::optional<rc::ReconciliationEngine> recon_;
    std::optional<o::ExecutionCircuitBreaker> breaker_;  // Outlives the engine.
    std::optional<o::VenueRateLimiter> limiter_;         // Outlives the engine.
    std::optional<o::OrchestrationEngine> engine_;
    std::uint64_t next_intent_ = 1;
    std::uint64_t next_client_ = rms_identity.first_client_order_id.value();
};

// Records of one type written by one producer (the engine by default).
std::vector<a::JournalRecord> engine_records(const std::vector<a::JournalRecord>& all, AT type,
                                             d::ProducerId producer = orchestration_source)
{
    std::vector<a::JournalRecord> out;
    for (const a::JournalRecord& rec : all) {
        if (rec.type == type && rec.producer == producer) {
            out.push_back(rec);
        }
    }
    return out;
}

std::vector<d::OrderTransition> journaled_transitions(const std::vector<a::JournalRecord>& all,
                                                      std::uint64_t id)
{
    std::vector<d::OrderTransition> out;
    for (const a::JournalRecord& rec : all) {
        if (rec.producer != orchestration_source ||
            (rec.type != AT::ORDER_STATE_TRANSITION && rec.type != AT::INVALID_TRANSITION)) {
            continue;
        }
        const auto t = a::decode_order_transition(rec.payload);
        check(t.has_value(), "journaled transition decodes");
        if (t.has_value() && t.value().client_order_id.value() == id) {
            out.push_back(t.value());
        }
    }
    return out;
}

std::vector<TE> events_of(const std::vector<d::OrderTransition>& transitions)
{
    std::vector<TE> out;
    for (const d::OrderTransition& t : transitions) {
        out.push_back(t.input.event);
    }
    return out;
}

// ---------------------------------------------------------------------------
// OrderEvent venue fill identifier (ADR-0003 D2)
// ---------------------------------------------------------------------------

d::OrderEvent event_of(T type, std::int64_t qty, std::optional<d::VenueFillId> id,
                       std::uint64_t order = 9'000, std::uint64_t n = 1,
                       std::int64_t price_in_units = price_units)
{
    const std::optional<d::Price> price =
        d::is_fill(type) ? std::optional<d::Price>{px(price_in_units)} : std::nullopt;
    return d::OrderEvent::create(header(n, at(0), venue_source), d::OrderId{order},
                                 d::ExternalOrderId::create("X-1"), type, d::Quantity{qty}, price,
                                 at(1), id)
        .value();
}

void test_fill_id_contract()
{
    const auto make = [](T type, std::int64_t qty, std::optional<d::VenueFillId> id) {
        const std::optional<d::Price> price =
            d::is_fill(type) ? std::optional<d::Price>{px(price_units)} : std::nullopt;
        return d::OrderEvent::create(header(1, at(0)), d::OrderId{1}, std::nullopt, type,
                                     d::Quantity{qty}, price, at(0), id);
    };
    for (const T type : {T::PARTIAL_FILL, T::FULL_FILL}) {
        const auto with = make(type, 5, fid("TRADE-1"));
        check(with.has_value() && with.value().venue_fill_id() == fid("TRADE-1"),
              "contract: a fill carries its venue fill ID");
        const auto without = make(type, 5, std::nullopt);
        check(without.has_value() && !without.value().venue_fill_id().has_value(),
              "contract: a fill may come without an ID (never applied by orchestration)");
        check(with.has_value() && without.has_value() && !(with.value() == without.value()),
              "contract: the ID is part of equality");
    }
    for (const T type :
         {T::ACK, T::REJECT, T::CANCEL_CONFIRMED, T::CANCEL_REJECTED, T::EXPIRY, T::SEND_UNKNOWN}) {
        const auto refused = make(type, 0, fid("TRADE-1"));
        check(!refused.has_value() && refused.error() == d::ContractError::FILL_FIELDS_INCONSISTENT,
              "contract: a non-fill event with a fill ID is refused");
        check(make(type, 0, std::nullopt).has_value(), "contract: a non-fill without an ID");
    }
    // The default argument keeps every existing caller unchanged.
    const auto legacy =
        d::OrderEvent::create(header(1, at(0)), d::OrderId{1}, std::nullopt, T::PARTIAL_FILL,
                              d::Quantity{3}, px(price_units), at(0));
    check(legacy.has_value() && !legacy.value().venue_fill_id().has_value(),
          "contract: no ID unless given");
    // Bounds of the identifier.
    check(!d::VenueFillId::create("").has_value(), "contract: empty fill ID refused");
    check(!d::VenueFillId::create(std::string(65, 'A')).has_value(),
          "contract: 65-byte fill ID refused");
    check(d::VenueFillId::create(std::string(64, 'A')).has_value(),
          "contract: 64-byte fill ID accepted");
    check(!d::VenueFillId::create("T 1").has_value(), "contract: space in fill ID refused");
}

// ---------------------------------------------------------------------------
// Payload codecs (TPLAT-053 audit_api encoders)
// ---------------------------------------------------------------------------

template <typename V> a::JournalError error_of(const a::JournalResult<V>& r)
{
    return r.has_value() ? static_cast<a::JournalError>(255) : r.failure().error;
}

// Every strict prefix of a payload fails as MALFORMED_RECORD, and so does one
// extra byte.
template <typename Decode>
void check_truncations(const Bytes& payload, Decode decode, const std::string& what)
{
    bool all = true;
    for (std::size_t n = 0; n < payload.size(); ++n) {
        const Bytes cut(payload.begin(), payload.begin() + static_cast<std::ptrdiff_t>(n));
        all = all && error_of(decode(cut)) == a::JournalError::MALFORMED_RECORD;
    }
    check(all, what + ": every truncation is MALFORMED_RECORD");
    Bytes longer = payload;
    longer.push_back(0);
    check(error_of(decode(longer)) == a::JournalError::MALFORMED_RECORD,
          what + ": a trailing byte is MALFORMED_RECORD");
}

template <typename Decode>
void check_byte(const Bytes& payload, std::size_t offset, std::uint8_t value, Decode decode,
                const std::string& what)
{
    Bytes changed = payload;
    changed[offset] = value;
    check(error_of(decode(changed)) == a::JournalError::MALFORMED_RECORD,
          what + " is MALFORMED_RECORD");
}

void test_order_event_codec()
{
    const auto decode = [](const Bytes& b) { return a::decode_order_event_record(b); };
    const std::vector<d::OrderEvent> events{
        event_of(T::ACK, 0, std::nullopt),
        event_of(T::PARTIAL_FILL, 4, fid("TRADE-0001")),
        event_of(T::FULL_FILL, 6, std::nullopt),
        event_of(T::CANCEL_REJECTED, 0, std::nullopt),
        d::OrderEvent::create(header(7, at(3)), d::OrderId{77}, std::nullopt, T::SEND_UNKNOWN,
                              d::Quantity{0}, std::nullopt, at(4))
            .value(),
        event_of(T::FULL_FILL, 1, fid(std::string(64, 'Z'))),
    };
    for (const d::OrderEvent& e : events) {
        const auto enc = a::encode_order_event_record(e);
        check(enc.has_value(), "order event: encodes");
        if (!enc.has_value()) {
            continue;
        }
        const auto dec = a::decode_order_event_record(enc.value());
        check(dec.has_value() && dec.value() == e, "order event: round trip");
        check(enc.value()[0] == a::order_event_record_format_version, "order event: version");
        const auto again = a::encode_order_event_record(e);
        check(again.has_value() && again.value() == enc.value(), "order event: deterministic");
        const auto entry = a::order_event_entry(e, at(9), orchestration_source);
        check(entry.has_value() && entry.value().type == AT::ORDER_EVENT &&
                  entry.value().timestamp == at(9) &&
                  entry.value().producer == orchestration_source &&
                  entry.value().payload == enc.value(),
              "order event: journal entry");
    }
    // Layout of an ACK without an external ID: 0 version, 1-32 header, 33-40
    // client order ID, 41 ext flag, 42 ext length, 43 type, 44-51 quantity, 52
    // price flag, 53-60 price, 61-68 time, 69 fill ID flag, 70 fill ID length.
    const d::OrderEvent ack = events[4];
    const Bytes plain = a::encode_order_event_record(ack).value();
    check(plain.size() == 71u, "order event: ACK payload is 71 bytes");
    check_truncations(plain, decode, "order event");
    check_byte(plain, 0, 2, decode, "order event: version 2");
    check_byte(plain, 41, 2, decode, "order event: ext flag 2");
    check_byte(plain, 42, 1, decode, "order event: ext length behind an absent flag");
    check_byte(plain, 43, 8, decode, "order event: undefined type");
    check_byte(plain, 44, 1, decode, "order event: quantity on an ACK");
    check_byte(plain, 52, 1, decode, "order event: price on an ACK");
    check_byte(plain, 53, 1, decode, "order event: price behind an absent flag");
    check_byte(plain, 69, 2, decode, "order event: fill ID flag 2");
    check_byte(plain, 70, 1, decode, "order event: fill ID length behind an absent flag");
    check_byte(plain, 33, 0, decode, "order event: zero client order ID (byte 0 of 77)");
    {
        // A present fill ID of length zero is not a valid identifier.
        Bytes b = plain;
        b[69] = 1;
        check(error_of(decode(b)) == a::JournalError::MALFORMED_RECORD,
              "order event: empty fill ID is MALFORMED_RECORD");
    }
    {
        // A fill ID on an ACK: the factory refuses it.
        const Bytes with_id = a::encode_order_event_record(events[1]).value();
        Bytes b = with_id;
        const std::size_t type_at = 43u + 3u;  // After "X-1".
        check(b[type_at] == static_cast<std::uint8_t>(T::PARTIAL_FILL), "order event: type offset");
        b[type_at] = static_cast<std::uint8_t>(T::ACK);
        check(error_of(decode(b)) == a::JournalError::MALFORMED_RECORD,
              "order event: a fill ID on a non-fill is MALFORMED_RECORD");
        Bytes space = with_id;
        space.back() = ' ';
        check(error_of(decode(space)) == a::JournalError::MALFORMED_RECORD,
              "order event: a space in the fill ID is MALFORMED_RECORD");
    }
    const auto undefined =
        d::OrderEvent::create(header(1, at(0)), d::OrderId{1}, std::nullopt, static_cast<T>(8),
                              d::Quantity{0}, std::nullopt, at(0));
    check(undefined.has_value() &&
              error_of(a::encode_order_event_record(undefined.value())) ==
                  a::JournalError::INVALID_ENTRY &&
              error_of(a::order_event_entry(undefined.value(), at(0), orchestration_source)) ==
                  a::JournalError::INVALID_ENTRY,
          "order event: an undefined type is not encoded");
}

// Transitions of every outcome, built by a real state machine.
std::vector<d::OrderTransition> sample_transitions()
{
    std::vector<d::OrderTransition> out;
    auto m = d::OrderStateMachine::create(d::OrderId{42}, terms_of(inst_a, d::Side::BUY, 10), at(0))
                 .value();
    out.push_back(m.apply(d::OrderInput::signal(TE::RMS_APPROVE, at(1))));
    out.push_back(m.apply(d::OrderInput::signal(TE::SEND_ACCEPTED, at(2))));
    out.push_back(m.apply(d::OrderInput::signal(TE::SEND_OUTCOME_UNKNOWN, at(3))));
    out.push_back(m.apply(
        d::OrderInput::query_result(TE::QUERY_FOUND_PARTIALLY_FILLED, d::Quantity{4}, at(4))));
    out.push_back(m.apply(d::OrderInput::fill(TE::PARTIAL_FILL, d::Quantity{2}, at(5))));
    out.push_back(m.apply(d::OrderInput::signal(TE::ACK, at(6))));  // INVALID: NOT_IN_TABLE.
    out.push_back(m.apply(d::OrderInput::resolution(S::CANCELLED, d::Quantity{6}, at(7))));
    out.push_back(m.apply(d::OrderInput::fill(TE::PARTIAL_FILL, d::Quantity{1}, at(8))));  // Late.
    out.push_back(m.apply(d::OrderInput{TE::FULL_FILL, at(9), std::nullopt, std::nullopt,
                                        std::nullopt}));  // MALFORMED_INPUT.
    return out;
}

void test_order_transition_codec()
{
    const auto decode = [](const Bytes& b) { return a::decode_order_transition(b); };
    const auto samples = sample_transitions();
    std::set<Outcome> outcomes;
    for (const d::OrderTransition& t : samples) {
        outcomes.insert(t.outcome);
        const auto enc = a::encode_order_transition(t);
        check(enc.has_value() && enc.value().size() == a::order_transition_payload_bytes,
              "transition: encodes to 51 bytes");
        if (!enc.has_value()) {
            continue;
        }
        const auto dec = a::decode_order_transition(enc.value());
        check(dec.has_value() && dec.value() == t, "transition: round trip");
        const auto entry = a::order_transition_entry(t, at(9), orchestration_source);
        const AT want =
            t.outcome == Outcome::INVALID ? AT::INVALID_TRANSITION : AT::ORDER_STATE_TRANSITION;
        check(a::order_transition_type(t) == want && entry.has_value() &&
                  entry.value().type == want && entry.value().payload == enc.value(),
              "transition: INVALID_TRANSITION exactly for INVALID outcomes");
    }
    check(outcomes.size() == 3u, "transition: all three outcomes sampled");

    const Bytes applied = a::encode_order_transition(samples[3]).value();   // Query report.
    const Bytes invalid = a::encode_order_transition(samples[5]).value();   // NOT_IN_TABLE.
    const Bytes resolved = a::encode_order_transition(samples[6]).value();  // Resolution.
    check_truncations(applied, decode, "transition");
    // Offsets: 0 version, 1-8 ID, 9 from, 10 to, 11 event, 12-19 at, 20 fill
    // flag, 21-28 fill, 29 reported flag, 30-37 reported, 38 resolved flag, 39
    // resolved, 40 outcome, 41 reason flag, 42 reason, 43-50 cumulative.
    check_byte(applied, 0, 2, decode, "transition: version 2");
    {
        Bytes zero = applied;
        std::fill(zero.begin() + 1, zero.begin() + 9, std::uint8_t{0});
        check(error_of(decode(zero)) == a::JournalError::MALFORMED_RECORD,
              "transition: zero client order ID");
    }
    check_byte(applied, 9, 14, decode, "transition: undefined from");
    check_byte(applied, 10, 14, decode, "transition: undefined to");
    check_byte(applied, 11, 25, decode, "transition: undefined event");
    check_byte(applied, 20, 2, decode, "transition: fill flag 2");
    check_byte(applied, 21, 1, decode, "transition: fill behind an absent flag");
    check_byte(applied, 29, 2, decode, "transition: reported flag 2");
    check_byte(applied, 39, 1, decode, "transition: resolved value behind an absent flag");
    check_byte(applied, 40, 3, decode, "transition: undefined outcome");
    check_byte(applied, 41, 1, decode, "transition: reason on an APPLIED outcome");
    check_byte(applied, 42, 1, decode, "transition: reason value behind an absent flag");
    check_byte(invalid, 41, 0, decode, "transition: INVALID without a reason");
    check_byte(invalid, 42, 8, decode, "transition: undefined reason");
    check_byte(resolved, 39, 14, decode, "transition: undefined resolved state");

    // The encoder refuses what the decoder would refuse.
    d::OrderTransition bad = samples[3];
    bad.client_order_id = d::OrderId{0};
    check(error_of(a::encode_order_transition(bad)) == a::JournalError::INVALID_ENTRY,
          "transition: zero client order ID not encoded");
    bad = samples[3];
    bad.invalid_reason = d::InvalidTransitionReason::OVERFILL;
    check(error_of(a::encode_order_transition(bad)) == a::JournalError::INVALID_ENTRY,
          "transition: reason on an APPLIED outcome not encoded");
    bad = samples[5];
    bad.invalid_reason.reset();
    check(error_of(a::encode_order_transition(bad)) == a::JournalError::INVALID_ENTRY,
          "transition: INVALID without a reason not encoded");
    bad = samples[3];
    bad.to = static_cast<S>(14);
    check(error_of(a::encode_order_transition(bad)) == a::JournalError::INVALID_ENTRY &&
              error_of(a::order_transition_entry(bad, at(0), orchestration_source)) ==
                  a::JournalError::INVALID_ENTRY,
          "transition: undefined state not encoded");
    bad = samples[3];
    bad.input.event = static_cast<TE>(25);
    check(error_of(a::encode_order_transition(bad)) == a::JournalError::INVALID_ENTRY,
          "transition: undefined event not encoded");
}

void test_duplicate_codec()
{
    const auto decode = [](const Bytes& b) { return a::decode_duplicate_suppressed(b); };
    const a::DuplicateSuppressedRecord rec{d::OrderId{9'001}, fid("TRADE-7"),
                                           header(55, at(2), venue_source), T::PARTIAL_FILL, at(3)};
    const auto enc = a::encode_duplicate_suppressed(rec);
    check(enc.has_value(), "duplicate: encodes");
    if (!enc.has_value()) {
        return;
    }
    const Bytes& b = enc.value();
    check(b.size() == 1u + 8u + 1u + 7u + 32u + 1u + 8u, "duplicate: payload size");
    const auto dec = a::decode_duplicate_suppressed(b);
    check(dec.has_value() && dec.value() == rec, "duplicate: round trip");
    const auto entry = a::duplicate_suppressed_entry(rec, orchestration_source);
    check(entry.has_value() && entry.value().type == AT::DUPLICATE_SUPPRESSED &&
              entry.value().timestamp == at(3) && entry.value().payload == b,
          "duplicate: journal entry at the suppression time");
    check_truncations(b, decode, "duplicate");
    check_byte(b, 0, 2, decode, "duplicate: version 2");
    check_byte(b, 9, 0, decode, "duplicate: empty fill ID");
    check_byte(b, 10, ' ', decode, "duplicate: space in the fill ID");
    check_byte(b, 17 + 32, static_cast<std::uint8_t>(T::ACK), decode, "duplicate: non-fill type");
    check_byte(b, 17 + 32, 8, decode, "duplicate: undefined type");
    {
        Bytes zero = b;
        std::fill(zero.begin() + 1, zero.begin() + 9, std::uint8_t{0});
        check(error_of(decode(zero)) == a::JournalError::MALFORMED_RECORD,
              "duplicate: zero client order ID is MALFORMED_RECORD");
    }
    a::DuplicateSuppressedRecord bad = rec;
    bad.event_type = T::ACK;
    check(error_of(a::encode_duplicate_suppressed(bad)) == a::JournalError::INVALID_ENTRY,
          "duplicate: non-fill not encoded");
    bad = rec;
    bad.client_order_id = d::OrderId{0};
    check(error_of(a::duplicate_suppressed_entry(bad, orchestration_source)) ==
              a::JournalError::INVALID_ENTRY,
          "duplicate: zero client order ID not encoded");
    // The journal accepts the new type end to end.
    a::MemoryJournal journal;
    check(journal.append(entry.value()).has_value() && journal.read_all().has_value(),
          "duplicate: the journal stores and verifies a DUPLICATE_SUPPRESSED record");
}

// ---------------------------------------------------------------------------
// Configuration (ADR-0003 D5)
// ---------------------------------------------------------------------------

void test_config_checks()
{
    const o::OrchestrationConfig base = test_config();
    const d::Sha256Digest sum = o::config_checksum(base);
    check(!sum.is_zero() && sum == o::config_checksum(test_config()),
          "config: checksum deterministic and non-zero");
    check(!o::check_config(base, approved(base)).has_value(), "config: approved config accepted");

    // Every field is covered by the checksum.
    std::vector<o::OrchestrationConfig> changed(8, base);
    changed[0].version = *d::ConfigVersion::create("ORCH-TEST-2");
    changed[1].send_ack_window = d::Duration{send_window + 1};
    changed[2].cancel_ack_window = d::Duration{cancel_window + 1};
    changed[3].query_answer_max_age = d::Duration{answer_max_age + 1};
    changed[4].not_found_window = d::Duration{not_found_window + 1};
    changed[5].query_retry_backoff = d::Duration{backoff + 1};
    changed[6].max_query_attempts = max_attempts + 1;
    changed[7].max_fill_ids_per_order = fill_capacity + 1;
    std::set<std::string> digests;
    digests.insert(std::string(sum.bytes().begin(), sum.bytes().end()));
    for (std::size_t i = 0; i < 8; ++i) {
        const d::Sha256Digest s = o::config_checksum(changed[i]);
        digests.insert(std::string(s.bytes().begin(), s.bytes().end()));
        check(o::check_config(changed[i], approved(base)).has_value(),
              "config: a changed field no longer matches the approved record");
    }
    check(digests.size() == 9u, "config: every field changes the checksum");

    // Refusals, in order.
    const auto refused = [&](o::OrchestrationConfig c, o::ConfigError want, std::string_view what) {
        const auto got = o::check_config(c, approved(c));
        check(got == want, std::string{"config: "} + std::string{what});
        a::MemoryJournal journal;
        d::ManualClock clock{at(0)};
        auto matcher = ad::SimulatedMatcher::create(clock, sim_identity);
        VenueQueries queries{*matcher, clock};
        NullSink sink;
        auto kill = ks::KillSwitchController::create(journal, *matcher, sink, clock,
                                                     kill_switch_source, d::KillSwitchEpoch{1});
        auto trading = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0));
        check(!o::OrchestrationEngine::create(c, approved(c), journal, *matcher, queries, *kill,
                                              trading, clock, orchestration_source)
                   .has_value(),
              std::string{"config: engine refused: "} + std::string{what});
    };
    for (int field = 0; field < 5; ++field) {
        for (const std::int64_t v : {std::int64_t{0}, std::int64_t{-1}}) {
            o::OrchestrationConfig c = base;
            d::Duration* fields[] = {&c.send_ack_window, &c.cancel_ack_window,
                                     &c.query_answer_max_age, &c.not_found_window,
                                     &c.query_retry_backoff};
            *fields[field] = d::Duration{v};
            refused(c, o::ConfigError::NON_POSITIVE_WINDOW, "non-positive window");
        }
    }
    o::OrchestrationConfig c = base;
    c.max_query_attempts = 0;
    refused(c, o::ConfigError::ZERO_ATTEMPTS, "zero attempts");
    c = base;
    c.max_fill_ids_per_order = 0;
    refused(c, o::ConfigError::ZERO_CAPACITY, "zero capacity");
    check(o::check_config(base, d::ConfigRecord{*d::ConfigVersion::create("OTHER"), sum}) ==
              o::ConfigError::VERSION_MISMATCH,
          "config: version mismatch");
    check(o::check_config(base, d::ConfigRecord{base.version, d::Sha256Digest::zero()}) ==
              o::ConfigError::CHECKSUM_MISMATCH,
          "config: checksum mismatch");
    // An invalid producer is refused too.
    {
        a::MemoryJournal journal;
        d::ManualClock clock{at(0)};
        auto matcher = ad::SimulatedMatcher::create(clock, sim_identity);
        VenueQueries queries{*matcher, clock};
        NullSink sink;
        auto kill = ks::KillSwitchController::create(journal, *matcher, sink, clock,
                                                     kill_switch_source, d::KillSwitchEpoch{1});
        auto trading = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0));
        check(!o::OrchestrationEngine::create(base, approved(base), journal, *matcher, queries,
                                              *kill, trading, clock, d::ProducerId{0})
                   .has_value(),
              "config: producer zero refused");
        check(!o::OrchestrationEngine::create(
                   base, d::ConfigRecord{base.version, d::Sha256Digest::zero()}, journal, *matcher,
                   queries, *kill, trading, clock, orchestration_source)
                   .has_value(),
              "config: unapproved checksum refused");
    }
}

// ---------------------------------------------------------------------------
// FillDeduplicator (ADR-0003 D2, D3)
// ---------------------------------------------------------------------------

void test_deduplicator()
{
    check(!o::FillDeduplicator::create(0).has_value(), "dedup: capacity zero refused");
    auto dedup = o::FillDeduplicator::create(2);
    check(dedup.has_value() && dedup->capacity() == 2u, "dedup: created");
    if (!dedup) {
        return;
    }
    using FD = o::FillDisposition;
    check(dedup->admit(event_of(T::ACK, 0, std::nullopt)) == FD::NOT_A_FILL, "dedup: ACK");
    check(dedup->admit(event_of(T::PARTIAL_FILL, 1, std::nullopt)) == FD::MISSING_ID,
          "dedup: fill without ID");
    check(dedup->seen_count(d::OrderId{9'000}) == 0u, "dedup: nothing remembered yet");
    check(dedup->admit(event_of(T::PARTIAL_FILL, 1, fid("A"))) == FD::APPLY, "dedup: first A");
    // Also what a second execution with the same identifier and identical
    // terms would give: indistinguishable from a redelivery here, so
    // reconciliation stays the check for it (ADR-0003 Addendum 2, residual).
    check(dedup->admit(event_of(T::PARTIAL_FILL, 1, fid("A"), 9'000, 2)) == FD::DUPLICATE,
          "dedup: A again (another event ID) is a duplicate");
    // A seen identifier with other terms is a CONFLICT, never a duplicate
    // (ADR-0003 Addendum 2, finding F1); the memory keeps the first terms.
    check(dedup->admit(event_of(T::FULL_FILL, 1, fid("A"))) == FD::CONFLICT,
          "dedup: A as a full fill (another event type) is a conflict");
    check(dedup->admit(event_of(T::PARTIAL_FILL, 2, fid("A"))) == FD::CONFLICT,
          "dedup: A with another quantity is a conflict");
    check(dedup->admit(event_of(T::PARTIAL_FILL, 1, fid("A"), 9'000, 3, price_units + 1)) ==
              FD::CONFLICT,
          "dedup: A with another price is a conflict");
    check(dedup->admit(event_of(T::PARTIAL_FILL, 1, fid("A"), 9'000, 4)) == FD::DUPLICATE &&
              dedup->seen_count(d::OrderId{9'000}) == 1u,
          "dedup: a conflict remembers nothing; the first terms still match");
    check(dedup->admit(event_of(T::PARTIAL_FILL, 1, fid("A"), 9'001)) == FD::APPLY,
          "dedup: the same ID on another order is new");
    check(dedup->admit(event_of(T::PARTIAL_FILL, 1, fid("B"))) == FD::APPLY, "dedup: B");
    check(dedup->admit(event_of(T::PARTIAL_FILL, 1, fid("C"))) == FD::CAPACITY_EXCEEDED,
          "dedup: C exceeds the capacity of 2");
    check(dedup->admit(event_of(T::PARTIAL_FILL, 1, fid("B"))) == FD::DUPLICATE,
          "dedup: a known ID is still a duplicate when full");
    check(dedup->admit(event_of(T::PARTIAL_FILL, 5, fid("B"))) == FD::CONFLICT,
          "dedup: a known ID with other terms is a conflict when full");
    check(dedup->seen_count(d::OrderId{9'000}) == 2u && dedup->seen_count(d::OrderId{9'001}) == 1u,
          "dedup: counts per order");
    check(dedup->has_seen(d::OrderId{9'000}, fid("A")) &&
              !dedup->has_seen(d::OrderId{9'000}, fid("C")) &&
              !dedup->has_seen(d::OrderId{1}, fid("A")),
          "dedup: has_seen");
    auto other = o::FillDeduplicator::create(2);
    check(other.has_value() && !(*other == *dedup), "dedup: equality sees the memory");
}

// ---------------------------------------------------------------------------
// Engine: sends, fills, and de-duplication
// ---------------------------------------------------------------------------

constexpr std::uint64_t first_id = rms_identity.first_client_order_id.value();

void test_send_and_fills()
{
    Rig rig;
    const auto id = rig.place(script_of(
        {sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4), fill(3 * ms, T::FULL_FILL, 6)}));
    check(id == first_id && rig.state(id) == S::SUBMISSION_PENDING, "send: SUBMISSION_PENDING");
    check(rig.port().submits() == 1u, "send: one submit through the port");
    check(rig.kill().working_order_count() == 1u && rig.kill().in_flight_count() == 1u,
          "send: registered as working and in flight by the send gate");
    check(!rig.poll_at(1 * ms).has_value() && rig.state(id) == S::ACKNOWLEDGED,
          "send: ACK applied");
    check(rig.kill().in_flight_count() == 0u, "send: acknowledged to the kill switch");
    check(!rig.poll_at(3 * ms).has_value() && rig.state(id) == S::FILLED && rig.filled(id) == 10,
          "send: fills applied to FILLED");
    check(rig.kill().working_order_count() == 0u, "send: terminal order deregistered");
    const o::EngineCounters& c = rig.engine().counters();
    check(c.requests_sent == 1u && c.events_received == 3u && c.events_applied == 3u &&
              c.transitions == 5u && c.invalid_transitions == 0u && c.fail_closed_triggers == 0u,
          "send: counters");
    check(rig.trading_state() == State::PAPER && rig.engine().triggers().empty(),
          "send: no fail-closed trigger");

    const auto all = rig.records();
    check(events_of(journaled_transitions(all, id)) ==
              std::vector<TE>{TE::RMS_APPROVE, TE::SEND_ACCEPTED, TE::ACK, TE::PARTIAL_FILL,
                              TE::FULL_FILL},
          "send: every transition journaled in order");
    const auto events = engine_records(all, AT::ORDER_EVENT);
    check(events.size() == 3u, "send: every received event journaled");
    // Each event is journaled before the transition it causes (ADR-0003 D4).
    std::size_t fills_with_id = 0;
    for (const a::JournalRecord& rec : events) {
        const auto e = a::decode_order_event_record(rec.payload);
        check(e.has_value(), "send: ORDER_EVENT decodes");
        if (e.has_value() && d::is_fill(e.value().type()) && e.value().venue_fill_id()) {
            ++fills_with_id;
        }
        bool next_is_transition = false;
        for (const a::JournalRecord& later : all) {
            if (later.sequence.value() == rec.sequence.value() + 1u) {
                next_is_transition = later.type == AT::ORDER_STATE_TRANSITION;
            }
        }
        check(next_is_transition, "send: ORDER_EVENT then its transition");
    }
    check(fills_with_id == 2u, "send: both fills journaled with their venue fill ID");
    check(rig.engine().deduplicator().seen_count(d::OrderId{id}) == 2u, "send: two IDs remembered");
}

void test_duplicate_fills()
{
    Rig rig;
    const auto id = rig.place(adversarial(script_of(
        {sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4).redelivered(d::Duration{3 * ms}),
         fill(6 * ms, T::FULL_FILL, 6).redelivered(d::Duration{1 * ms})})));
    (void)rig.poll_at(2 * ms);
    check(rig.state(id) == S::PARTIALLY_FILLED && rig.filled(id) == 4, "dup: first fill applied");
    (void)rig.poll_at(5 * ms);
    check(rig.state(id) == S::PARTIALLY_FILLED && rig.filled(id) == 4,
          "dup: redelivered fill not applied (no double count)");
    check(rig.engine().counters().duplicates_suppressed == 1u, "dup: one suppressed");
    (void)rig.poll_at(6 * ms);
    check(rig.state(id) == S::FILLED && rig.filled(id) == 10, "dup: final fill applied");
    (void)rig.poll_at(7 * ms);
    check(rig.state(id) == S::FILLED && rig.filled(id) == 10 &&
              rig.engine().counters().duplicates_suppressed == 2u &&
              rig.engine().counters().invalid_transitions == 0u,
          "dup: duplicate on a FILLED order suppressed, not an invalid transition");
    check(rig.trading_state() == State::PAPER && rig.engine().triggers().empty(),
          "dup: suppression is not a fail-closed condition");

    const auto all = rig.records();
    const auto suppressed = engine_records(all, AT::DUPLICATE_SUPPRESSED);
    check(engine_records(all, AT::ORDER_EVENT).size() == 5u && suppressed.size() == 2u,
          "dup: five events journaled as received, two suppressions");
    for (const a::JournalRecord& rec : suppressed) {
        const auto dec = a::decode_duplicate_suppressed(rec.payload);
        check(dec.has_value() && dec.value().client_order_id.value() == id,
              "dup: suppression record decodes");
        // The record right before it is the suppressed event, as received.
        bool previous_is_event = false;
        for (const a::JournalRecord& earlier : all) {
            if (earlier.sequence.value() + 1u == rec.sequence.value() &&
                earlier.type == AT::ORDER_EVENT) {
                const auto e = a::decode_order_event_record(earlier.payload);
                previous_is_event = e.has_value() && dec.has_value() &&
                                    e.value().venue_fill_id() == dec.value().venue_fill_id &&
                                    e.value().header() == dec.value().event_header;
            }
        }
        check(previous_is_event, "dup: ORDER_EVENT journaled first, then DUPLICATE_SUPPRESSED");
    }
    check(events_of(journaled_transitions(all, id)) ==
              std::vector<TE>{TE::RMS_APPROVE, TE::SEND_ACCEPTED, TE::ACK, TE::PARTIAL_FILL,
                              TE::FULL_FILL},
          "dup: no transition for a suppressed fill");
}

void test_fill_without_id()
{
    Rig rig;
    rig.port().strip_fill_ids(first_id);
    const auto id = rig.place(script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4)}));
    (void)rig.poll_at(2 * ms);
    check(rig.state(id) == S::RECONCILIATION_REQUIRED && rig.filled(id) == 0,
          "no ID: not applied; RECONCILIATION_REQUIRED");
    check(rig.engine().counters().fills_without_id == 1u &&
              rig.engine().counters().invalid_transitions == 1u,
          "no ID: counted");
    check(rig.trading_state() == State::HALTED &&
              rig.engine().triggers() == std::vector<Cause>{Cause::INVALID_ORDER_TRANSITION},
          "no ID: fails closed (INVALID_ORDER_TRANSITION)");
    {
        // The halt goes through the kill switch (TPLAT-068), which journals
        // the trading transition; the engine journals none of its own.
        const auto trading =
            engine_records(rig.records(), AT::TRADING_STATE_TRANSITION, kill_switch_source);
        const auto t = trading.size() == 1u ? ks::decode_trading_transition(trading[0].payload)
                                            : std::optional<d::TradingTransition>{};
        check(t.has_value() && t->to == d::GlobalTradingState::HALTED &&
                  t->input.cause == Cause::INVALID_ORDER_TRANSITION,
              "no ID: TRADING_STATE_TRANSITION journaled by the kill switch (PAPER -> HALTED)");
        check(engine_records(rig.records(), AT::TRADING_STATE_TRANSITION).empty(),
              "no ID: no duplicate TRADING_STATE_TRANSITION from the engine");
        const auto report = rig.engine().take_activation();
        check(rig.kill().is_active() && report && report->newly_activated &&
                  report->source == ks::ActivationSource::FAIL_CLOSED_TRIGGER &&
                  report->cause == Cause::INVALID_ORDER_TRANSITION &&
                  report->transition.to == d::GlobalTradingState::HALTED &&
                  report->cancels.working_orders == 1u,
              "no ID: the halt set the latch through activate_on_trigger");
    }
    const auto t = journaled_transitions(rig.records(), id);
    check(!t.empty() && t.back().outcome == Outcome::INVALID &&
              t.back().invalid_reason == d::InvalidTransitionReason::MALFORMED_INPUT &&
              t.back().input.event == TE::PARTIAL_FILL && !t.back().input.fill_quantity &&
              t.back().cumulative_filled == d::Quantity{0},
          "no ID: journaled as INVALID_TRANSITION, fill without quantity");
    check(rig.kill().working_order_count() == 1u, "no ID: still a working order to cancel");
}

void test_fill_capacity()
{
    Rig rig{test_config(2)};
    const auto id =
        rig.place(script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 1),
                             fill(3 * ms, T::PARTIAL_FILL, 1), fill(4 * ms, T::PARTIAL_FILL, 1)}));
    (void)rig.poll_at(3 * ms);
    check(rig.state(id) == S::PARTIALLY_FILLED && rig.filled(id) == 2, "capacity: two fills");
    (void)rig.poll_at(4 * ms);
    check(rig.state(id) == S::RECONCILIATION_REQUIRED && rig.filled(id) == 2,
          "capacity: third ID exceeds capacity 2: not applied, RECONCILIATION_REQUIRED");
    check(rig.engine().counters().fills_over_capacity == 1u &&
              rig.engine().deduplicator().seen_count(d::OrderId{id}) == 2u,
          "capacity: counted; memory stays bounded");
    check(rig.trading_state() == State::HALTED, "capacity: fails closed");
}

// A venue that reuses a fill identifier for a second execution (finding F1;
// ADR-0003 Addendum 2): a fill with a seen identifier and other terms is never
// suppressed. It is not applied, the order moves to RECONCILIATION_REQUIRED,
// and trading fails closed, so the position is never silently under-counted
// by it. An exact redelivery is still suppressed. The decision survives a
// rebuild from the journal.
void test_fill_id_conflict()
{
    // The same fill identifier as `e`, with other terms.
    const auto reuse = [](const d::OrderEvent& e, std::uint64_t n, T type, std::int64_t qty,
                          std::int64_t price) {
        return d::OrderEvent::create(header(n, e.header().produced_at(), e.header().producer()),
                                     e.client_order_id(), e.external_order_id(), type,
                                     d::Quantity{qty}, px(price), e.event_time(), e.venue_fill_id())
            .value();
    };
    struct Case {
        const char* name;
        T type;
        std::int64_t qty;
        std::int64_t price;
    };
    for (const Case& c : {Case{"quantity", T::PARTIAL_FILL, 3, price_units},
                          Case{"price", T::PARTIAL_FILL, 4, price_units + 1},
                          Case{"type", T::FULL_FILL, 4, price_units}}) {
        const std::string tag = std::string{"conflict ("} + c.name + "): ";
        Rig rig;
        const auto id =
            rig.place(script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4)}));
        (void)rig.poll_at(2 * ms);
        std::optional<d::OrderEvent> first;
        for (const d::OrderEvent& e : rig.port().delivered()) {
            if (!first && d::is_fill(e.type()) && e.client_order_id().value() == id) {
                first = e;
            }
        }
        check(first.has_value() && rig.state(id) == S::PARTIALLY_FILLED && rig.filled(id) == 4,
              tag + "first fill applied");
        if (!first) {
            continue;
        }
        // An exact redelivery first: still a duplicate.
        rig.port().deliver(*first);
        (void)rig.poll_at(3 * ms);
        check(rig.engine().counters().duplicates_suppressed == 1u &&
                  rig.engine().counters().fill_id_conflicts == 0u &&
                  rig.state(id) == S::PARTIALLY_FILLED && rig.trading_state() == State::PAPER,
              tag + "an exact redelivery is suppressed");
        rig.port().deliver(reuse(*first, 777, c.type, c.qty, c.price));
        (void)rig.poll_at(4 * ms);
        check(rig.state(id) == S::RECONCILIATION_REQUIRED && rig.filled(id) == 4,
              tag + "not applied; RECONCILIATION_REQUIRED");
        check(rig.engine().counters().fill_id_conflicts == 1u &&
                  rig.engine().counters().duplicates_suppressed == 1u &&
                  rig.engine().deduplicator().seen_count(d::OrderId{id}) == 1u,
              tag + "counted as a conflict, not as a duplicate");
        check(rig.trading_state() == State::HALTED && rig.kill().is_active() &&
                  rig.engine().triggers() == std::vector<Cause>{Cause::INVALID_ORDER_TRANSITION},
              tag + "fails closed through the kill switch (HALTED)");
        const auto all = rig.records();
        check(engine_records(all, AT::DUPLICATE_SUPPRESSED).size() == 1u,
              tag + "no DUPLICATE_SUPPRESSED record for the conflict");
        const auto t = journaled_transitions(all, id);
        check(!t.empty() && t.back().outcome == Outcome::INVALID &&
                  t.back().invalid_reason == d::InvalidTransitionReason::MALFORMED_INPUT &&
                  !t.back().input.fill_quantity && t.back().cumulative_filled == d::Quantity{4},
              tag + "journaled as INVALID_TRANSITION, fill without quantity");
        // The journal rebuilds to the same order and memory, and the rebuilt
        // memory keeps the first terms.
        auto rebuilt = o::rebuild_from_journal(all, orchestration_source, fill_capacity);
        o::RebuiltState* state = std::get_if<o::RebuiltState>(&rebuilt);
        bool same = state != nullptr && state->suppressed_duplicates == 1u &&
                    state->deduplicator == rig.engine().deduplicator();
        if (state != nullptr) {
            const auto it = state->orders.find(id);
            same = same && it != state->orders.end() &&
                   it->second == *rig.engine().order(d::OrderId{id});
        }
        check(same, tag + "the journal rebuilds the engine");
        if (state != nullptr) {
            check(state->deduplicator.admit(reuse(*first, 778, c.type, c.qty, c.price)) ==
                          o::FillDisposition::CONFLICT &&
                      state->deduplicator.admit(*first) == o::FillDisposition::DUPLICATE,
                  tag + "the rebuilt memory still tells a conflict from a redelivery");
        }
    }
}

// ---------------------------------------------------------------------------
// Engine: timeouts and queries (ADR-0003 D5, D6)
// ---------------------------------------------------------------------------

void test_send_timeout()
{
    Rig rig;
    const auto id =
        rig.place(script_of({sig(1 * ms, T::ACK)}, std::nullopt, ad::SubmitFate::RESPONSES_LOST));
    (void)rig.poll_at(send_window - 1);
    check(rig.state(id) == S::SUBMISSION_PENDING && rig.engine().counters().send_timeouts == 0u,
          "send timeout: not at window - 1 ns");
    (void)rig.poll_at(send_window);
    check(rig.engine().counters().send_timeouts == 1u, "send timeout: at the window");
    check(rig.state(id) == S::ACKNOWLEDGED && rig.queries().calls() == 1u,
          "send timeout: queried at once; found working -> ACKNOWLEDGED");
    check(events_of(journaled_transitions(rig.records(), id)) ==
              std::vector<TE>{TE::RMS_APPROVE, TE::SEND_ACCEPTED, TE::SEND_OUTCOME_UNKNOWN,
                              TE::QUERY_FOUND_WORKING},
          "send timeout: SEND_OUTCOME_UNKNOWN then QUERY_FOUND_WORKING");
    check(rig.trading_state() == State::HALTED &&
              rig.engine().triggers() == std::vector<Cause>{Cause::ORDER_STATE_UNKNOWN},
          "send timeout: U1 block activated on SUBMITTED_UNKNOWN");
    check(rig.kill().in_flight_count() == 0u && rig.kill().working_order_count() == 1u,
          "send timeout: found working: no longer in flight");
    check(rig.port().submits() == 1u, "send timeout: never re-sent");
}

void test_request_lost_not_found()
{
    Rig rig;
    const auto id = rig.place(script_of({}, std::nullopt, ad::SubmitFate::REQUEST_LOST));
    (void)rig.poll_at(send_window);
    check(rig.state(id) == S::SUBMITTED_UNKNOWN && rig.queries().calls() == 1u,
          "not found: NOT_FOUND before the window is not used");
    (void)rig.poll_at(send_window + backoff - 1);
    check(rig.queries().calls() == 1u, "not found: no attempt before the backoff");
    (void)rig.poll_at(send_window + backoff);
    (void)rig.poll_at(send_window + 2 * backoff);
    check(rig.state(id) == S::SUBMITTED_UNKNOWN && rig.queries().calls() == 3u,
          "not found: retried every backoff");
    (void)rig.poll_at(not_found_window);
    check(rig.queries().calls() == 4u && rig.state(id) == S::RECONCILIATION_REQUIRED,
          "not found: NOT_FOUND after the window -> RECONCILIATION_REQUIRED");
    const auto t = journaled_transitions(rig.records(), id);
    check(!t.empty() && t.back().input.event == TE::QUERY_NOT_FOUND, "not found: QUERY_NOT_FOUND");
    check(rig.engine().counters().query_answers_unusable == 3u &&
              rig.engine().counters().query_answers_applied == 1u,
          "not found: counted");
    (void)rig.poll_at(not_found_window + 5 * backoff);
    check(rig.queries().calls() == 4u, "not found: no more queries once resolved");
    check(rig.port().submits() == 1u, "not found: never re-sent");
}

void test_query_unavailable()
{
    Rig rig;
    auto sc = script_of({sig(1 * ms, T::SEND_UNKNOWN)});
    sc.on_query =
        std::vector<ad::ScriptedQuery>(max_attempts, ad::ScriptedQuery::of(QF::UNAVAILABLE));
    const auto id = rig.place(sc);
    (void)rig.poll_at(1 * ms);
    check(rig.state(id) == S::SUBMITTED_UNKNOWN && rig.queries().calls() == 1u,
          "unavailable: first attempt at once");
    for (std::uint32_t k = 1; k < max_attempts; ++k) {
        const std::int64_t due = 1 * ms + static_cast<std::int64_t>(k) * backoff;
        (void)rig.poll_at(due - 1);
        check(rig.queries().calls() == k, "unavailable: nothing before the backoff");
        (void)rig.poll_at(due);
    }
    check(rig.queries().calls() == max_attempts && rig.state(id) == S::RECONCILIATION_REQUIRED,
          "unavailable: QUERY_UNAVAILABLE after max attempts");
    const auto t = journaled_transitions(rig.records(), id);
    check(!t.empty() && t.back().input.event == TE::QUERY_UNAVAILABLE &&
              t.back().outcome == Outcome::APPLIED,
          "unavailable: QUERY_UNAVAILABLE row applied");
}

// The venue holds the order from time 0; the query runs at 10 ms, so a stale
// record (as of 10 ms minus its age) still shows it.
void test_stale_answers()
{
    {
        Rig rig;
        auto sc = script_of({sig(10 * ms, T::SEND_UNKNOWN)});
        sc.on_query = {ad::ScriptedQuery::stale(d::Duration{answer_max_age + 1})};
        const auto id = rig.place(sc);
        (void)rig.poll_at(10 * ms);
        check(rig.state(id) == S::SUBMITTED_UNKNOWN &&
                  rig.engine().counters().query_answers_unusable == 1u,
              "stale: an answer older than the max age is not used");
        (void)rig.poll_at(10 * ms + backoff);
        check(rig.state(id) == S::ACKNOWLEDGED, "stale: the next fresh answer is used");
    }
    {
        Rig rig;
        auto sc = script_of({sig(10 * ms, T::SEND_UNKNOWN)});
        sc.on_query = {ad::ScriptedQuery::stale(d::Duration{answer_max_age})};
        const auto id = rig.place(sc);
        (void)rig.poll_at(10 * ms);
        check(rig.state(id) == S::ACKNOWLEDGED, "stale: an answer exactly max age old is used");
    }
}

// Every answer shape for an order in SUBMITTED_UNKNOWN (ordered quantity 10).
void test_query_answer_matrix()
{
    struct Case {
        std::string name;
        o::QueryStatus status;
        std::optional<S> venue_state;
        std::int64_t filled;
        std::int64_t as_of;     // Relative to the poll time.
        std::optional<S> want;  // nullopt: not usable, still SUBMITTED_UNKNOWN.
        Outcome outcome = Outcome::APPLIED;
    };
    std::vector<Case> cases{
        {"found working", o::QueryStatus::FOUND, S::ACKNOWLEDGED, 0, 0, S::ACKNOWLEDGED},
        {"found partial", o::QueryStatus::FOUND, S::PARTIALLY_FILLED, 4, 0, S::PARTIALLY_FILLED},
        {"found filled", o::QueryStatus::FOUND, S::FILLED, 10, 0, S::FILLED},
        {"found rejected", o::QueryStatus::FOUND, S::REJECTED, 0, 0, S::REJECTED},
        {"working with fills contradicts", o::QueryStatus::FOUND, S::ACKNOWLEDGED, 3, 0,
         S::RECONCILIATION_REQUIRED, Outcome::INVALID},
        {"filled short contradicts", o::QueryStatus::FOUND, S::FILLED, 9, 0,
         S::RECONCILIATION_REQUIRED, Outcome::INVALID},
        {"partial complete contradicts", o::QueryStatus::FOUND, S::PARTIALLY_FILLED, 10, 0,
         S::RECONCILIATION_REQUIRED, Outcome::INVALID},
        {"overfill contradicts", o::QueryStatus::FOUND, S::PARTIALLY_FILLED, 11, 0,
         S::RECONCILIATION_REQUIRED, Outcome::INVALID},
        {"rejected with fills contradicts", o::QueryStatus::FOUND, S::REJECTED, 2, 0,
         S::RECONCILIATION_REQUIRED, Outcome::INVALID},
        {"found without state", o::QueryStatus::FOUND, std::nullopt, 0, 0, std::nullopt},
        {"not found early", o::QueryStatus::NOT_FOUND, std::nullopt, 0, 0, std::nullopt},
        {"unavailable", o::QueryStatus::UNAVAILABLE, std::nullopt, 0, 0, std::nullopt},
        {"from the future", o::QueryStatus::FOUND, S::ACKNOWLEDGED, 0, 1, std::nullopt},
        {"one ns too old", o::QueryStatus::FOUND, S::ACKNOWLEDGED, 0, -(answer_max_age + 1),
         std::nullopt},
        {"exactly max age", o::QueryStatus::FOUND, S::ACKNOWLEDGED, 0, -answer_max_age,
         S::ACKNOWLEDGED},
    };
    for (const S s : d::all_order_states) {
        if (s != S::ACKNOWLEDGED && s != S::PARTIALLY_FILLED && s != S::FILLED &&
            s != S::REJECTED) {
            cases.push_back(Case{"found " + name(s) + " has no row", o::QueryStatus::FOUND, s, 0, 0,
                                 std::nullopt});
        }
    }
    check(cases.size() == 25u, "matrix: 25 answer shapes");
    for (const Case& c : cases) {
        Rig rig;
        rig.queries().queue(first_id, o::OrderQueryAnswer{c.status, at(1 * ms + c.as_of),
                                                          c.venue_state, d::Quantity{c.filled}});
        const auto id = rig.place(script_of({sig(1 * ms, T::SEND_UNKNOWN)}));
        (void)rig.poll_at(1 * ms);
        const std::string l = "matrix: " + c.name;
        check(rig.queries().calls() == 1u, l + ": queried once");
        if (!c.want) {
            check(rig.state(id) == S::SUBMITTED_UNKNOWN &&
                      rig.engine().counters().query_answers_unusable == 1u,
                  l + ": not used; still SUBMITTED_UNKNOWN, got " + name(rig.state(id)));
            continue;
        }
        check(rig.state(id) == *c.want, l + ": state " + name(rig.state(id)));
        const auto t = journaled_transitions(rig.records(), id);
        check(!t.empty() && t.back().outcome == c.outcome, l + ": outcome");
        if (c.outcome == Outcome::INVALID) {
            check(rig.engine().triggers().size() == 1u, l + ": block re-activated (U5)");
        }
    }
}

// ---------------------------------------------------------------------------
// Engine: cancels, expiry, blocked sends
// ---------------------------------------------------------------------------

void test_cancels()
{
    {
        Rig rig;
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value() &&
                  rig.state(id) == S::CANCEL_PENDING && rig.port().cancels() == 1u,
              "cancel: CANCEL_PENDING after one cancel");
        check(rig.engine().request_cancel(d::OrderId{id}) == o::OrderCallError::NOT_CANCELLABLE,
              "cancel: no second cancel while pending");
        (void)rig.poll_at(3 * ms);
        check(rig.state(id) == S::CANCELLED && rig.kill().working_order_count() == 0u,
              "cancel: CANCELLED and deregistered");
        check(rig.engine().request_cancel(d::OrderId{id}) == o::OrderCallError::NOT_CANCELLABLE,
              "cancel: a terminal order is not cancellable");
        check(rig.engine().request_cancel(d::OrderId{424'242}) == o::OrderCallError::UNKNOWN_ORDER,
              "cancel: unknown order");
        check(rig.trading_state() == State::PAPER, "cancel: no fail-closed trigger");
    }
    {
        Rig rig;
        auto sc = script_of({sig(1 * ms, T::ACK)}, confirm_cancel());
        sc.cancel_fate = ad::CancelFate::RESPONSES_LOST;
        const auto id = rig.place(sc);
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value(), "cancel timeout: sent");
        (void)rig.poll_at(2 * ms + cancel_window - 1);
        check(rig.state(id) == S::CANCEL_PENDING, "cancel timeout: not at window - 1 ns");
        (void)rig.poll_at(2 * ms + cancel_window);
        check(rig.state(id) == S::RECONCILIATION_REQUIRED &&
                  rig.engine().counters().cancel_timeouts == 1u,
              "cancel timeout: CANCEL_TIMEOUT at the window");
        check(rig.trading_state() == State::HALTED &&
                  rig.engine().triggers() == std::vector<Cause>{Cause::ORDER_STATE_UNKNOWN},
              "cancel timeout: fails closed (U1)");
    }
    {
        Rig rig;
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.matcher().disconnect().has_value(), "cancel refused: venue down");
        check(rig.engine().request_cancel(d::OrderId{id}) == o::OrderCallError::PORT_REFUSED &&
                  rig.state(id) == S::CANCEL_REQUESTED &&
                  rig.engine().counters().cancels_refused == 1u,
              "cancel refused: stays CANCEL_REQUESTED");
        rig.set_time(3 * ms);
        check(!rig.matcher().reconnect().has_value(), "cancel refused: venue back");
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value() &&
                  rig.state(id) == S::CANCEL_PENDING,
              "cancel refused: retried by calling again");
    }
}

void test_expiry_and_blocks()
{
    {
        // Refused by the port as expired.
        Rig rig;
        const auto request = rig.approve(script_of({sig(1 * ms, T::ACK)}));
        rig.set_time(5 * sec);
        const auto result = rig.engine().send_request(*request);
        const auto id = request->client_order_id().value();
        check(result.status == Status::APPROVAL_EXPIRED && rig.state(id) == S::RMS_REJECTED,
              "expiry: expired at the port -> APPROVAL_EXPIRED");
        check(rig.kill().working_order_count() == 0u, "expiry: deregistered");
    }
    {
        // Not sent (venue down): stays approved until its expiry; never re-sent.
        Rig rig;
        const auto request = rig.approve(script_of({sig(1 * ms, T::ACK)}));
        const auto id = request->client_order_id().value();
        check(!rig.matcher().disconnect().has_value(), "not sent: venue down");
        const auto result = rig.engine().send_request(*request);
        check(result.status == Status::NOT_SENT && result.gate &&
                  result.gate->port_error == E::VENUE_UNREACHABLE &&
                  rig.state(id) == S::RISK_APPROVED,
              "not sent: stays RISK_APPROVED");
        check(rig.engine().send_request(*request).status == Status::DUPLICATE_ORDER,
              "not sent: never sent again");
        (void)rig.poll_at(5 * sec - 1);
        check(rig.state(id) == S::RISK_APPROVED, "not sent: still approved before expiry");
        (void)rig.poll_at(5 * sec);
        check(rig.state(id) == S::RMS_REJECTED && rig.engine().counters().approvals_expired == 1u,
              "not sent: APPROVAL_EXPIRED at expiry");
        check(rig.port().submits() == 1u, "not sent: one refused submit only");
    }
    {
        // Blocked by the kill switch: journaled by the gate; SEND_BLOCKED.
        Rig rig;
        const auto request = rig.approve(script_of({sig(1 * ms, T::ACK)}));
        const auto id = request->client_order_id().value();
        (void)rig.kill().activate_by_operator(operator_id, "orchestration test", rig.trading());
        const auto result = rig.engine().send_request(*request);
        check(result.status == Status::BLOCKED && rig.state(id) == S::RMS_REJECTED &&
                  rig.port().submits() == 0u,
              "blocked: SEND_BLOCKED, nothing submitted");
        std::size_t blocked = 0;
        for (const a::JournalRecord& rec : rig.records()) {
            blocked += rec.type == AT::BLOCKED_BY_KILL_SWITCH ? 1u : 0u;
        }
        check(blocked == 1u && rig.engine().counters().requests_blocked == 1u,
              "blocked: BLOCKED_BY_KILL_SWITCH journaled once");
    }
    {
        // A duplicate request is refused before the gate.
        Rig rig;
        const auto request = rig.approve(script_of({sig(1 * ms, T::ACK)}));
        check(rig.engine().send_request(*request).status == Status::SENT &&
                  rig.engine().send_request(*request).status == Status::DUPLICATE_ORDER &&
                  rig.port().submits() == 1u,
              "duplicate request: refused, one submit");
    }
}

// ---------------------------------------------------------------------------
// Engine: kill-switch trip with orders in flight (ADR-0003 D11)
// ---------------------------------------------------------------------------

void test_trip_with_in_flight()
{
    Rig rig;
    const auto a_id = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
    (void)rig.poll_at(1 * ms);
    // B: acknowledged at the venue, but the ack is lost; no cancel scripted.
    const auto b_id =
        rig.place(script_of({sig(1 * ms, T::ACK)}, std::nullopt, ad::SubmitFate::RESPONSES_LOST));
    // C: as B, but its cancel reaches the venue and the answer is lost.
    auto c_script =
        script_of({sig(1 * ms, T::ACK)}, confirm_cancel(), ad::SubmitFate::RESPONSES_LOST);
    c_script.cancel_fate = ad::CancelFate::RESPONSES_LOST;
    const auto c_id = rig.place(c_script);
    check(rig.kill().in_flight_count() == 2u, "trip: B and C in flight");

    rig.set_time(2 * ms);
    const ks::ActivationReport report =
        rig.kill().activate_by_operator(operator_id, "orchestration trip", rig.trading());
    check(report.cancels.sent_orders == std::vector<d::OrderId>{d::OrderId{a_id}} &&
              report.cancels.in_flight_orders == 2u &&
              report.cancels.in_flight_sent == std::vector<d::OrderId>{d::OrderId{c_id}} &&
              report.cancels.in_flight_failures.size() == 1u &&
              report.cancels.in_flight_failures[0].client_order_id == d::OrderId{b_id},
          "trip: A acknowledged, B and C in flight");
    rig.engine().apply_cancel_summary(report.cancels);
    check(rig.state(a_id) == S::CANCEL_PENDING, "trip: A CANCEL_APPROVED, CANCEL_SENT");
    check(rig.state(b_id) == S::SUBMITTED_UNKNOWN && rig.state(c_id) == S::SUBMITTED_UNKNOWN,
          "trip: in-flight orders SEND_OUTCOME_UNKNOWN");

    (void)rig.poll_at(3 * ms);
    check(rig.state(a_id) == S::CANCELLED, "trip: A cancelled");
    check(rig.state(b_id) == S::ACKNOWLEDGED, "trip: B found working by the query");
    check(rig.state(c_id) == S::SUBMITTED_UNKNOWN,
          "trip: C found CANCELLED (no query row): not usable");
    check(rig.kill().in_flight_count() == 1u && rig.kill().working_order_count() == 2u,
          "trip: B acknowledged to the kill switch; A deregistered");
    for (std::uint32_t k = 1; k < max_attempts; ++k) {
        (void)rig.poll_at(3 * ms + static_cast<std::int64_t>(k) * backoff);
    }
    check(rig.state(c_id) == S::RECONCILIATION_REQUIRED,
          "trip: C to RECONCILIATION_REQUIRED after max unusable answers");
    check(rig.engine().triggers().empty(),
          "trip: no engine trigger outside PAPER/SHADOW (the activation halted trading)");
    check(rig.port().submits() == 3u, "trip: nothing re-sent");
}

// ---------------------------------------------------------------------------
// Engine: unknown orders, malformed events, connection events, clock
// ---------------------------------------------------------------------------

void test_unknown_and_malformed()
{
    {
        Rig rig;
        rig.port().deliver(event_of(T::ACK, 0, std::nullopt, 424'242, 7));
        (void)rig.poll_at(1 * ms);
        check(rig.engine().counters().events_for_unknown_orders == 1u &&
                  engine_records(rig.records(), AT::ORDER_EVENT).size() == 1u,
              "unknown order: journaled as received");
        check(rig.trading_state() == State::HALTED &&
                  rig.engine().triggers() == std::vector<Cause>{Cause::ORDER_STATE_UNKNOWN},
              "unknown order: fails closed (ORDER_STATE_UNKNOWN)");
    }
    {
        Rig rig;
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}));
        (void)rig.poll_at(1 * ms);
        rig.port().deliver(d::OrderEvent::create(header(99, at(1 * ms), venue_source),
                                                 d::OrderId{id}, std::nullopt, static_cast<T>(8),
                                                 d::Quantity{0}, std::nullopt, at(1 * ms))
                               .value());
        (void)rig.poll_at(2 * ms);
        check(rig.engine().counters().malformed_events == 1u &&
                  engine_records(rig.records(), AT::ORDER_EVENT).size() == 1u &&
                  rig.state(id) == S::ACKNOWLEDGED,
              "malformed: undefined event type neither journaled nor applied");
        check(rig.trading_state() == State::HALTED, "malformed: fails closed");
        check(rig.engine().available(), "malformed: the engine stays available");
    }
    {
        Rig rig;
        rig.port().fail_next_advance(E::ADAPTER_FAILED);
        check(rig.poll_at(1 * ms) == E::ADAPTER_FAILED && rig.engine().counters().port_errors == 1u,
              "port error: reported by poll()");
    }
}

void test_connection_events()
{
    {
        Rig rig;
        check(rig.trading_state() == State::PAPER, "disconnect: PAPER");
        rig.engine().on_disconnect();
        check(rig.engine().triggers() == std::vector<Cause>{Cause::EXECUTION_DISCONNECT} &&
                  rig.trading_state() == State::HALTED,
              "disconnect with no order: EXECUTION_DISCONNECT");
        // Through the kill switch (TPLAT-068): the latch is set, the cause is
        // the engine's, and recovery needs the reset first.
        const auto report = rig.engine().take_activation();
        check(rig.kill().is_active() && rig.kill().cause() == Cause::EXECUTION_DISCONNECT &&
                  rig.kill().source() == ks::ActivationSource::FAIL_CLOSED_TRIGGER && report &&
                  report->cause == Cause::EXECUTION_DISCONNECT &&
                  report->cancels.working_orders == 0u,
              "disconnect with no order: the latch is set (EXECUTION_DISCONNECT)");
        (void)rig.recover();
        check(rig.trading_state() == State::HALTED,
              "disconnect with no order: recovery refused while latched");
        check(!rig.reset_latch().has_value(), "disconnect with no order: latch reset");
        (void)rig.recover();
        check(rig.trading_state() == State::RECONCILING,
              "disconnect with no order: recovery after the reset");
    }
    {
        Rig rig;
        rig.engine().on_adapter_restart();
        check(rig.engine().triggers() == std::vector<Cause>{Cause::ORDER_STATE_UNKNOWN},
              "restart with no order: ORDER_STATE_UNKNOWN");
    }
    {
        Rig rig;
        const auto working = rig.place(script_of({sig(1 * ms, T::ACK)}));
        const auto filled = rig.place(script_of({fill(1 * ms, T::FULL_FILL, order_qty)}));
        (void)rig.poll_at(1 * ms);
        check(rig.state(working) == S::ACKNOWLEDGED && rig.state(filled) == S::FILLED,
              "disconnect: one working, one filled");
        rig.engine().on_disconnect();
        check(rig.state(working) == S::RECONCILIATION_REQUIRED && rig.state(filled) == S::FILLED,
              "disconnect: non-terminal orders to RECONCILIATION_REQUIRED only");
        check(rig.engine().triggers() == std::vector<Cause>{Cause::ORDER_STATE_UNKNOWN},
              "disconnect: one trigger (the order block), then no second one");
    }
}

// TPLAT-068 ruling, option (a): how an engine halt goes through the kill
// switch.
void test_engine_halt_routing()
{
    {
        // The cancel summary is applied when the call returns, never inside
        // the order loop: the first order's RESTART halts trading and the
        // kill switch cancels both orders, yet the second order still takes
        // RESTART before anything else.
        Rig rig;
        const auto first = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        const auto second = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.engine().on_adapter_restart();
        const auto report = rig.engine().take_activation();
        check(report && report->cancels.sent_orders.size() == 2u,
              "routing: the halt's cancels went to both working orders");
        for (const std::uint64_t id : {first, second}) {
            const auto t = journaled_transitions(rig.records(), id);
            bool restart_first = false;
            bool cancel_approved = false;
            for (std::size_t k = 0; k < t.size(); ++k) {
                if (t[k].from == S::ACKNOWLEDGED) {
                    restart_first = t[k].input.event == TE::RESTART;
                }
                cancel_approved = cancel_approved || t[k].input.event == TE::CANCEL_APPROVED;
            }
            check(restart_first && !cancel_approved && rig.state(id) == S::RECONCILIATION_REQUIRED,
                  "routing: order " + std::to_string(id) +
                      " took RESTART first; no cancel applied inside the loop");
        }
    }
    {
        // The activation's own journal failure latches the engine
        // unavailable, as any journal failure does.
        Rig rig;
        rig.journal().fail_at(rig.journal().appends() + 1u);
        rig.engine().on_disconnect();
        const auto report = rig.engine().take_activation();
        check(rig.kill().is_active() && rig.trading_state() == State::HALTED && report &&
                  report->journal_failure.has_value(),
              "routing: activation journaled to the failed journal");
        check(!rig.engine().available() && rig.engine().journal_failure().has_value() &&
                  rig.engine().triggers() == std::vector<Cause>{Cause::EXECUTION_DISCONNECT},
              "routing: the activation's journal failure latches the engine unavailable");
    }
    {
        // Once trading is not live nothing more is raised: a second
        // disconnect while HALTED does not activate the kill switch again.
        Rig rig;
        rig.engine().on_disconnect();
        (void)rig.engine().take_activation();
        const d::KillSwitchEpoch epoch = rig.kill().epoch();
        rig.engine().on_disconnect();
        check(!rig.engine().take_activation().has_value() && rig.kill().epoch() == epoch &&
                  rig.engine().counters().fail_closed_triggers == 1u &&
                  rig.engine().triggers().size() == 1u,
              "routing: no second activation while HALTED");
    }
}

void test_clock_regression()
{
    Rig rig;
    const auto request = rig.approve(script_of({sig(1 * ms, T::ACK)}));
    (void)rig.poll_at(5 * ms);
    check(!rig.poll_at(5 * ms).has_value(), "clock: equal readings are fine");
    check(rig.poll_at(5 * ms - 1) == E::CLOCK_REGRESSION, "clock: one ns back is a regression");
    check(rig.engine().clock_regressed() && !rig.engine().available() &&
              rig.engine().triggers() == std::vector<Cause>{Cause::TIME_UNRELIABLE} &&
              rig.trading_state() == State::HALTED,
          "clock: fails closed (TIME_UNRELIABLE)");
    // Through the kill switch (TPLAT-068 ruling 2): its activation is at the
    // kill switch's own clock reading, the backward one.
    {
        const auto report = rig.engine().take_activation();
        check(rig.kill().is_active() && report && report->cause == Cause::TIME_UNRELIABLE &&
                  report->at == at(5 * ms - 1),
              "clock: the latch is set at the kill switch's reading");
    }
    check(rig.engine().send_request(*request).status == Status::ENGINE_UNAVAILABLE &&
              rig.port().submits() == 0u,
          "clock: nothing sent afterwards");
    check(rig.poll_at(10 * ms) == E::CLOCK_REGRESSION &&
              rig.engine().request_cancel(d::OrderId{1}) == o::OrderCallError::ENGINE_UNAVAILABLE,
          "clock: latched");
    // TPLAT-067: whatever was journaled at the regressed reading is stored at
    // the previous record's time; record times never decrease.
    const auto records = rig.memory().read_all();
    const auto order =
        records.has_value() ? std::optional{a::check_time_order(records.value())} : std::nullopt;
    check(order && order->has_value() && order->value().backward_steps == 0u,
          "clock: journal record times never decrease");
}

// A journal failure at every write of a small day: whichever component's
// append fails, the engine ends unavailable and trading is not PAPER.
std::uint64_t journal_day(Rig& rig)
{
    const auto try_place = [&](ad::OrderScript script) {
        const auto request = rig.approve(std::move(script));
        if (request) {
            (void)rig.engine().send_request(*request);
        }
    };
    try_place(adversarial(script_of(
        {sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4).redelivered(d::Duration{1 * ms})},
        confirm_cancel())));
    (void)rig.poll_at(2 * ms);
    (void)rig.poll_at(3 * ms);
    (void)rig.engine().request_cancel(d::OrderId{first_id});
    (void)rig.poll_at(4 * ms);
    rig.set_time(5 * ms);
    try_place(script_of({sig(1 * ms, T::ACK)}));
    (void)rig.poll_at(6 * ms);
    // The day ends with an engine write: the first fill delivered once more
    // (suppressed), or, if it never arrived, an event for an unknown order.
    std::optional<d::OrderEvent> again;
    for (const d::OrderEvent& e : rig.port().delivered()) {
        if (!again && d::is_fill(e.type()) && e.client_order_id().value() == first_id) {
            again = e;
        }
    }
    rig.port().deliver(again ? *again : event_of(T::ACK, 0, std::nullopt, 424'242, 9));
    (void)rig.poll_at(7 * ms);
    return rig.journal().appends();
}

void test_journal_failure_at_every_write()
{
    // Refused approvals inside the faulted runs are expected, not failures.
    const int failures_before = g_failures;
    std::uint64_t total = 0;
    {
        Rig rig;
        total = journal_day(rig);
        check(rig.engine().available() && rig.trading_state() == State::PAPER &&
                  rig.state(first_id) == S::CANCELLED &&
                  rig.state(first_id + 1) == S::ACKNOWLEDGED &&
                  rig.engine().counters().duplicates_suppressed == 2u,
              "journal fault: the clean day");
    }
    const int clean_failures = g_failures - failures_before;
    int ok = 0;
    int engine_writes_hit = 0;
    for (std::uint64_t n = 1; n <= total; ++n) {
        Rig rig;
        rig.journal().fail_at(n);
        const int saved_failures = g_failures;
        g_quiet = true;
        (void)journal_day(rig);
        g_quiet = false;
        g_failures = saved_failures;  // Expected refusals after the fault.
        const bool halted = rig.memory().halted();
        const bool engine_saw = rig.engine().journal_failure().has_value();
        const bool closed = rig.trading_state() != State::PAPER && !rig.engine().available();
        const bool verifies = rig.memory().read_all().has_value();
        ok += (halted && engine_saw && closed && verifies) ? 1 : 0;
        engine_writes_hit += engine_saw ? 1 : 0;
    }
    check(clean_failures == 0, "journal fault: clean day had no failure");
    check(total >= 20u,
          "journal fault: the day writes at least 20 records (" + std::to_string(total) + ")");
    check(ok == static_cast<int>(total),
          "journal fault: every one of " + std::to_string(total) +
              " failure points ends halted, unavailable, not PAPER, and verifiable (" +
              std::to_string(ok) + ")");
    check(engine_writes_hit == static_cast<int>(total),
          "journal fault: the engine always sees the failure");

    // The approval transition cannot be journaled: the request is not sent.
    {
        Rig rig;
        const auto request = rig.approve(script_of({sig(1 * ms, T::ACK)}));
        rig.journal().fail_at(rig.journal().appends() + 1u);
        const auto result = rig.engine().send_request(*request);
        const auto id = request->client_order_id().value();
        check(result.status == Status::NOT_SENT && !result.gate && rig.port().submits() == 0u &&
                  rig.state(id) == S::RISK_APPROVED,
              "journal fault: approval not journaled -> nothing sent");
        check(!rig.engine().available() && rig.trading_state() == State::HALTED &&
                  rig.engine().triggers() == std::vector<Cause>{Cause::JOURNAL_WRITE_FAILURE},
              "journal fault: fails closed (JOURNAL_WRITE_FAILURE)");
        check(rig.kill().is_active() && rig.kill().cause() == Cause::JOURNAL_WRITE_FAILURE,
              "journal fault: the latch is set (TPLAT-068)");
        check(rig.engine().send_request(*request).status == Status::ENGINE_UNAVAILABLE,
              "journal fault: unavailable afterwards");
    }
}

// ---------------------------------------------------------------------------
// Rebuild from the journal and restore (ADR-0003 D3, D4)
// ---------------------------------------------------------------------------

// A day with every kind of record: fills, duplicates, a fill without an ID,
// a cancel timeout, a send timeout settled by the query, and a cancelled
// order.
void rebuild_day(Rig& rig)
{
    rig.port().strip_fill_ids(first_id + 3);
    (void)rig.place(adversarial(script_of(
        {sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4).redelivered(d::Duration{2 * ms}),
         fill(3 * ms, T::FULL_FILL, 6).redelivered(d::Duration{2 * ms})})));
    auto lost_cancel = script_of({sig(1 * ms, T::ACK)}, confirm_cancel());
    lost_cancel.cancel_fate = ad::CancelFate::RESPONSES_LOST;
    (void)rig.place(lost_cancel, inst_b);
    (void)rig.place(script_of({sig(1 * ms, T::ACK)}, std::nullopt, ad::SubmitFate::RESPONSES_LOST));
    (void)rig.place(script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 2)}), inst_b);
    (void)rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
    for (std::int64_t step = 1; step <= 30; ++step) {
        (void)rig.poll_at(step * ms);
        if (step == 2) {
            (void)rig.engine().request_cancel(d::OrderId{first_id + 1});
            (void)rig.engine().request_cancel(d::OrderId{first_id + 4});
        }
    }
}

void test_rebuild_and_restore()
{
    Rig rig;
    rebuild_day(rig);
    const o::OrchestrationEngine& live = rig.engine();
    // The fill without an ID halts trading at 2 ms through the kill switch
    // (TPLAT-068): its cancel of the in-flight order gives that order
    // SEND_OUTCOME_UNKNOWN before its send timeout, and the query settles it.
    check(live.counters().duplicates_suppressed == 2u && live.counters().fills_without_id == 1u &&
              live.counters().cancel_timeouts == 1u && live.counters().send_timeouts == 0u &&
              live.counters().query_answers_applied >= 1u && live.triggers().size() == 1u,
          "rebuild: the day has every record kind");
    check(rig.state(first_id) == S::FILLED &&
              rig.state(first_id + 1) == S::RECONCILIATION_REQUIRED &&
              rig.state(first_id + 2) == S::ACKNOWLEDGED &&
              rig.state(first_id + 3) == S::RECONCILIATION_REQUIRED &&
              rig.state(first_id + 4) == S::CANCELLED,
          "rebuild: the day's final states");

    const auto records = rig.records();
    const auto rebuilt = o::rebuild_from_journal(records, orchestration_source, fill_capacity);
    const auto* state = std::get_if<o::RebuiltState>(&rebuilt);
    check(state != nullptr, "rebuild: succeeds on the untouched journal");
    if (state == nullptr) {
        return;
    }
    check(state->orders.size() == live.order_count(), "rebuild: every order");
    bool same = true;
    for (const d::OrderId id : live.order_ids()) {
        const auto it = state->orders.find(id.value());
        same = same && it != state->orders.end() && it->second == *live.order(id);
    }
    check(same, "rebuild: every order state machine identical to the live one");
    check(state->deduplicator == live.deduplicator(), "rebuild: identical de-duplication memory");
    check(state->suppressed_duplicates == live.counters().duplicates_suppressed &&
              state->order_events == live.counters().events_received &&
              state->transitions == live.counters().transitions,
          "rebuild: every record accounted for");

    // Tampering fails closed.
    const auto error_of_rebuild = [&](const std::vector<a::JournalRecord>& recs,
                                      std::uint32_t capacity) -> std::optional<o::RebuildError> {
        const auto r = o::rebuild_from_journal(recs, orchestration_source, capacity);
        const auto* f = std::get_if<o::RebuildFailure>(&r);
        if (f == nullptr) {
            return std::nullopt;
        }
        return f->error;
    };
    const auto without = [&](AT type, std::size_t nth) {
        std::vector<a::JournalRecord> out;
        std::size_t seen = 0;
        for (const a::JournalRecord& rec : records) {
            if (rec.type == type && seen++ == nth) {
                continue;
            }
            out.push_back(rec);
        }
        return out;
    };
    const auto doubled = [&](AT type) {
        std::vector<a::JournalRecord> out;
        bool done = false;
        for (const a::JournalRecord& rec : records) {
            out.push_back(rec);
            if (rec.type == type && !done) {
                out.push_back(rec);
                done = true;
            }
        }
        return out;
    };
    check(error_of_rebuild(without(AT::DUPLICATE_SUPPRESSED, 0), fill_capacity) ==
              o::RebuildError::SUPPRESSION_MISMATCH,
          "rebuild: a missing suppression record is a mismatch");
    check(error_of_rebuild(without(AT::DUPLICATE_SUPPRESSED, 1), fill_capacity) ==
              o::RebuildError::SUPPRESSION_MISMATCH,
          "rebuild: a missing last suppression record is a mismatch (end check)");
    check(error_of_rebuild(doubled(AT::DUPLICATE_SUPPRESSED), fill_capacity) ==
              o::RebuildError::SUPPRESSION_MISMATCH,
          "rebuild: an extra suppression record is a mismatch");
    check(error_of_rebuild(records, 1) == o::RebuildError::SUPPRESSION_MISMATCH,
          "rebuild: another capacity reaches other decisions (mismatch)");
    check(error_of_rebuild(records, 0) == o::RebuildError::INVALID_CAPACITY,
          "rebuild: capacity zero refused");
    check(error_of_rebuild(without(AT::RISK_DECISION, 0), fill_capacity) ==
              o::RebuildError::MISSING_TERMS,
          "rebuild: an order without its approved decision");
    check(error_of_rebuild(doubled(AT::RISK_DECISION), fill_capacity) ==
              o::RebuildError::CONFLICTING_TERMS,
          "rebuild: two approvals for one client order ID");
    {
        auto changed = records;
        for (a::JournalRecord& rec : changed) {
            if (rec.type == AT::ORDER_STATE_TRANSITION && rec.producer == orchestration_source) {
                const auto t = a::decode_order_transition(rec.payload);
                if (t.has_value() && t.value().input.event == TE::ACK) {
                    rec.payload[10] = static_cast<std::uint8_t>(S::PARTIALLY_FILLED);
                    break;
                }
            }
        }
        check(error_of_rebuild(changed, fill_capacity) == o::RebuildError::TRANSITION_MISMATCH,
              "rebuild: a changed transition result is a mismatch");
    }
    {
        auto changed = records;
        for (a::JournalRecord& rec : changed) {
            if (rec.type == AT::ORDER_EVENT && rec.producer == orchestration_source) {
                rec.payload[0] = 9;
                break;
            }
        }
        check(error_of_rebuild(changed, fill_capacity) == o::RebuildError::MALFORMED_RECORD,
              "rebuild: an undecodable record is MALFORMED_RECORD");
    }
    {
        const auto r = o::rebuild_from_journal(records, d::ProducerId{999}, fill_capacity);
        const auto* other = std::get_if<o::RebuiltState>(&r);
        check(other != nullptr && other->orders.empty() && other->transitions == 0u,
              "rebuild: another producer's view holds no orders");
    }

    // Restore: rebuilt orders, RESTART for every non-terminal one, the same
    // de-duplication memory.
    const o::OrchestrationConfig config = test_config();
    check(!o::OrchestrationEngine::restore(test_config(3), approved(test_config(3)), rig.journal(),
                                           rig.port(), rig.queries(), rig.kill(), rig.trading(),
                                           rig.clock(), orchestration_source, *state)
               .has_value(),
          "restore: refused when the capacity differs from the config");
    rig.set_time(40 * ms);
    auto restored = o::OrchestrationEngine::restore(
        config, approved(config), rig.journal(), rig.port(), rig.queries(), rig.kill(),
        rig.trading(), rig.clock(), orchestration_source, *state);
    check(restored.has_value(), "restore: engine restored");
    if (!restored) {
        return;
    }
    check(restored->order_count() == live.order_count(), "restore: every order held");
    bool restarted = true;
    for (const d::OrderId id : restored->order_ids()) {
        const S before = live.order(id)->state();
        const S after = restored->order(id)->state();
        restarted = restarted && (d::is_terminal(before) ? after == before
                                                         : after == S::RECONCILIATION_REQUIRED);
    }
    check(restarted, "restore: non-terminal orders RESTART to RECONCILIATION_REQUIRED");
    check(restored->deduplicator() == live.deduplicator(), "restore: same de-dup memory");
    // A redelivered fill after the restart is still suppressed.
    std::optional<d::OrderEvent> first_fill;
    for (const d::OrderEvent& e : rig.port().delivered()) {
        if (!first_fill && d::is_fill(e.type()) && e.client_order_id().value() == first_id) {
            first_fill = e;
        }
    }
    check(first_fill.has_value(), "restore: the first fill was delivered");
    if (first_fill) {
        rig.port().deliver(*first_fill);
        rig.set_time(41 * ms);
        (void)restored->poll();
        check(restored->counters().duplicates_suppressed == 1u &&
                  restored->order(d::OrderId{first_id})->state() == S::FILLED,
              "restore: a redelivered fill is suppressed after the restart");
    }
    // The extended journal still rebuilds to the restored engine.
    const auto again = o::rebuild_from_journal(rig.records(), orchestration_source, fill_capacity);
    const auto* again_state = std::get_if<o::RebuiltState>(&again);
    bool same_again = again_state != nullptr;
    if (again_state != nullptr) {
        for (const d::OrderId id : restored->order_ids()) {
            const auto it = again_state->orders.find(id.value());
            same_again =
                same_again && it != again_state->orders.end() && it->second == *restored->order(id);
        }
        same_again = same_again && again_state->deduplicator == restored->deduplicator();
    }
    check(same_again, "restore: the journal after the restart rebuilds the restored engine");

    // TPLAT-079: the RESTART a restore applies is not an adapter fault.
    auto breaker = o::ExecutionCircuitBreaker::create(breaker_config(1, 0), rig.clock());
    check(breaker.has_value(), "restore: breaker created");
    if (!breaker) {
        return;
    }
    auto with_breaker = o::OrchestrationEngine::restore(
        config, approved(config), rig.journal(), rig.port(), rig.queries(), rig.kill(),
        rig.trading(), rig.clock(), orchestration_source, *state, &*breaker);
    check(with_breaker.has_value() && with_breaker->circuit_breaker() == &*breaker &&
              breaker->faults() == 0u && breaker->allows_send(),
          "restore: the restore's RESTART is not a breaker fault");

    // TPLAT-081: restore() hands the rate limiter to the engine.
    auto limiter = o::VenueRateLimiter::create(rate_config());
    check(limiter.has_value(), "restore: limiter created");
    if (!limiter) {
        return;
    }
    auto with_limiter = o::OrchestrationEngine::restore(
        config, approved(config), rig.journal(), rig.port(), rig.queries(), rig.kill(),
        rig.trading(), rig.clock(), orchestration_source, *state, nullptr, &*limiter);
    check(with_limiter.has_value() && with_limiter->rate_limiter() == &*limiter &&
              with_limiter->circuit_breaker() == nullptr,
          "restore: the rate limiter is handed to the restored engine");
}

// ---------------------------------------------------------------------------
// U1-U5 acceptance (order-state-machine.md section 4.1; ADR-0003 D8)
// ---------------------------------------------------------------------------

struct Path {
    std::string_view name;
    bool resolvable;          // The venue can settle the subject.
    Cause first_trigger;      // The cause that activated the block.
    bool subject_unresolved;  // Still unresolved once the path is driven.
};

// A bystander on instrument B (ACK, partial fill 4: long 4 on B), then the
// subject on instrument A driven into the unknown state by one path. Every
// path runs through the engine; the test only drives time and the venue.
std::uint64_t drive_path(Rig& rig, std::string_view path, std::uint64_t& bystander)
{
    bystander = rig.place(
        script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4)}, confirm_cancel()),
        inst_b);
    (void)rig.poll_at(3 * ms);
    std::uint64_t id = 0;
    if (path == "send_unknown_query_unavailable") {
        auto sc = script_of({sig(1 * ms, T::SEND_UNKNOWN)});
        sc.on_query =
            std::vector<ad::ScriptedQuery>(max_attempts, ad::ScriptedQuery::of(QF::UNAVAILABLE));
        id = rig.place(sc);
        for (std::uint32_t k = 0; k < max_attempts; ++k) {
            (void)rig.poll_at(4 * ms + static_cast<std::int64_t>(k) * backoff);
        }
    } else if (path == "timeout_responses_lost") {
        id = rig.place(
            script_of({sig(1 * ms, T::ACK)}, std::nullopt, ad::SubmitFate::RESPONSES_LOST));
        (void)rig.poll_at(3 * ms + send_window);
    } else if (path == "timeout_request_lost") {
        id = rig.place(script_of({}, std::nullopt, ad::SubmitFate::REQUEST_LOST));
        for (std::int64_t t = 3 * ms + send_window; t <= 3 * ms + not_found_window; t += backoff) {
            (void)rig.poll_at(t);
        }
    } else if (path == "disconnect") {
        id = rig.place(script_of({sig(1 * ms, T::ACK), fill(5 * ms, T::FULL_FILL, order_qty)}));
        (void)rig.poll_at(5 * ms);
        check(!rig.matcher().disconnect().has_value(), "path: venue disconnect");
        rig.engine().on_disconnect();
        rig.set_time(10 * ms);
        check(!rig.matcher().reconnect().has_value(), "path: venue reconnect");
    } else if (path == "restart") {
        id = rig.place(script_of({sig(1 * ms, T::ACK), fill(5 * ms, T::FULL_FILL, order_qty)}));
        (void)rig.poll_at(5 * ms);
        check(!rig.matcher().restart().has_value(), "path: adapter restart");
        rig.engine().on_adapter_restart();
    } else if (path == "cancel_timeout") {
        auto sc = script_of({sig(1 * ms, T::ACK)}, confirm_cancel());
        sc.cancel_fate = ad::CancelFate::RESPONSES_LOST;
        id = rig.place(sc);
        (void)rig.poll_at(5 * ms);
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value(), "path: cancel sent");
        (void)rig.poll_at(5 * ms + cancel_window);
    } else if (path == "query_stale") {
        auto sc = script_of({sig(1 * ms, T::SEND_UNKNOWN)});
        sc.on_query = std::vector<ad::ScriptedQuery>(
            max_attempts, ad::ScriptedQuery::stale(d::Duration{answer_max_age + 1}));
        id = rig.place(sc);
        for (std::uint32_t k = 0; k < max_attempts; ++k) {
            (void)rig.poll_at(4 * ms + static_cast<std::int64_t>(k) * backoff);
        }
    } else if (path == "fill_without_id") {
        rig.port().strip_fill_ids(first_id + 1);
        id = rig.place(script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4)}));
        (void)rig.poll_at(5 * ms);
    } else if (path == "late_fill") {
        id = rig.place(adversarial(script_of(
            {sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4).lagged(d::Duration{10 * ms})},
            confirm_cancel())));
        (void)rig.poll_at(5 * ms);
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value(), "path: cancel sent");
        (void)rig.poll_at(20 * ms);
    }
    return id;
}

void test_unknown_state_policy()
{
    const std::vector<Path> paths = {
        {"send_unknown_query_unavailable", true, Cause::ORDER_STATE_UNKNOWN, true},
        {"timeout_responses_lost", true, Cause::ORDER_STATE_UNKNOWN, false},
        {"timeout_request_lost", false, Cause::ORDER_STATE_UNKNOWN, true},
        {"disconnect", true, Cause::ORDER_STATE_UNKNOWN, true},
        {"restart", true, Cause::ORDER_STATE_UNKNOWN, true},
        {"cancel_timeout", true, Cause::ORDER_STATE_UNKNOWN, true},
        {"query_stale", true, Cause::ORDER_STATE_UNKNOWN, true},
        {"fill_without_id", true, Cause::INVALID_ORDER_TRANSITION, true},
        {"late_fill", true, Cause::INVALID_ORDER_TRANSITION, true},
    };
    for (const Path& path : paths) {
        Rig rig;
        const std::string p{path.name};
        std::uint64_t bystander = 0;
        const std::uint64_t id = drive_path(rig, path.name, bystander);
        const std::uint64_t sends = rig.port().submits();
        const std::uint64_t cancels = rig.port().cancels();

        // U1: the block activated, by the engine, on the first unknown state,
        // and trading failed closed to HALTED.
        check(!rig.engine().triggers().empty() &&
                  rig.engine().triggers().front() == path.first_trigger,
              p + ": U1 block activated by the engine");
        check(rig.engine().counters().fail_closed_triggers == 1u,
              p + ": U1 one trigger (later conditions find trading HALTED)");
        check(rig.trading_state() == State::HALTED, p + ": U1 trading HALTED");
        check(rc::is_unresolved(rig.state(id)) == path.subject_unresolved,
              p + ": subject unresolved as expected, got " + name(rig.state(id)));
        rig.set_time(100 * ms);
        for (const auto& [instrument, side] : std::vector<std::pair<d::InstrumentId, d::Side>>{
                 {inst_a, d::Side::BUY}, {inst_a, d::Side::SELL}, {inst_b, d::Side::BUY}}) {
            const auto res = rig.probe(instrument, side, 2);
            check(rejected(res), p + ": U1 new intent rejected");
            if (rig.engine().unresolved_count() > 0u) {
                check(has_code(res, Code::RMS_RECONCILIATION_REQUIRED),
                      p + ": U1 RMS_RECONCILIATION_REQUIRED while unresolved");
            }
        }
        // U2: no pre-approved action: risk-reducing is refused too.
        check(rejected(rig.probe(inst_b, d::Side::SELL, 2)),
              p + ": U2 risk-reducing order refused (none pre-approved)");
        check(rig.port().submits() == sends, p + ": U1 zero further sends");

        // U3: the block itself sends no cancel. The halt went through the kill
        // switch (TPLAT-068 ruling, option (a)): the latch is set, and the
        // kill-switch policy sent one cancel to each working order.
        const auto activation = rig.engine().take_activation();
        check(rig.kill().is_active() && activation.has_value() && activation->newly_activated &&
                  activation->source == ks::ActivationSource::FAIL_CLOSED_TRIGGER &&
                  activation->cause == path.first_trigger,
              p + ": U3 the halt set the kill-switch latch (TPLAT-068)");
        check(!rig.engine().take_activation().has_value(), p + ": U3 activation reported once");
        check(rig.port().cancels() == cancels, p + ": U3 no further cancel sent by the block");
        const bool swept =
            activation && std::find(activation->cancels.sent_orders.begin(),
                                    activation->cancels.sent_orders.end(),
                                    d::OrderId{bystander}) != activation->cancels.sent_orders.end();

        // U2: cancels and queries still go through while blocked: the venue
        // confirms the kill switch's cancel of the bystander.
        (void)rig.poll_at(102 * ms);
        const auto by = rig.matcher().query_order(d::OrderId{bystander});
        const auto* by_answer = std::get_if<ad::OrderQueryAnswer>(&by);
        const S venue_by =
            by_answer != nullptr && by_answer->order ? by_answer->order->state : S::INTENT_RECEIVED;
        if (path.name == "disconnect") {
            // The venue was down: both cancels failed (request_cancels()
            // resends them), and the bystander still works at the venue.
            check(!swept && activation && activation->cancels.failures.size() == 2u &&
                      venue_by == S::PARTIALLY_FILLED && rc::is_unresolved(rig.state(bystander)),
                  p + ": U3 cancels failed while disconnected; bystander working, unresolved");
        } else {
            check(swept && venue_by == S::CANCELLED,
                  p + ": U3 the kill switch cancelled the bystander at the venue");
            // After an adapter restart the bystander is unresolved until
            // reconciliation; otherwise the confirmation is applied.
            check(path.name == "restart" ? rc::is_unresolved(rig.state(bystander))
                                         : rig.state(bystander) == S::CANCELLED,
                  p + ": U2 the bystander's cancel went through while blocked");
        }
        check(rig.matcher().query_venue().index() == 0, p + ": U2 venue query answered");

        rig.set_time(110 * ms);
        // Two-step recovery (TPLAT-068): OPERATOR_RECOVERY is refused while
        // the latch is set, then the operator's reset clears it.
        (void)rig.recover();
        check(rig.trading_state() == State::HALTED, p + ": U4 recovery refused while latched");
        check(!rig.reset_latch().has_value() && !rig.kill().is_active(),
              p + ": U4 latch reset by the operator");
        if (!path.resolvable) {
            (void)rig.recover();
            check(rig.resolve() == 0u, p + ": U4 nothing to resolve");
            check(!is_match(rig.reconcile()), p + ": U4 no MATCH");
            check(rejected(rig.probe(inst_a, d::Side::BUY, 2)) && rig.port().submits() == sends,
                  p + ": U4 still blocked, no send");
            continue;
        }
        // U4 (a): settle through the engine from the venue view.
        (void)rig.recover();
        (void)rig.resolve();
        check(rig.engine().unresolved_count() == 0u, p + ": U4 (a) no unresolved order");
        (void)rig.enable();
        check(rig.trading_state() != State::PAPER, p + ": U4 enable before MATCH refused");
        check(rejected(rig.probe(inst_a, d::Side::BUY, 2)), p + ": U4 blocked before MATCH");
        if (rig.trading_state() != State::RECONCILING) {
            (void)rig.recover();
        }
        // U4 (b): MATCH, still blocked without the human enable.
        check(is_match(rig.reconcile()), p + ": U4 (b) MATCH");
        check(rejected(rig.probe(inst_a, d::Side::BUY, 2)) && rig.port().submits() == sends,
              p + ": U4 MATCH without the enable still blocks");
        // U4 (c): the human enable after the MATCH clears it.
        (void)rig.enable();
        check(rig.trading_state() == State::PAPER, p + ": U4 (c) human enable");
        rig.set_time(200 * ms);
        const auto next = rig.place(script_of({sig(1 * ms, T::ACK)}));
        check(next != 0u && rig.port().submits() == sends + 1u,
              p + ": U4 exactly one new send after clearing");

        // U5: an invalid transition re-activates the block (an unsolicited
        // cancel rejection on a working order has no row).
        const auto again = rig.place(
            adversarial(script_of({sig(1 * ms, T::ACK), sig(2 * ms, T::CANCEL_REJECTED)})));
        (void)rig.poll_at(210 * ms);
        check(rig.state(again) == S::RECONCILIATION_REQUIRED,
              p + ": U5 invalid transition -> RECONCILIATION_REQUIRED");
        check(rig.trading_state() == State::HALTED &&
                  rig.engine().triggers().back() == Cause::INVALID_ORDER_TRANSITION,
              p + ": U5 block re-activated, HALTED");
        check(rejected(rig.probe(inst_b, d::Side::BUY, 2)), p + ": U5 new intents rejected again");
    }
}

// ---------------------------------------------------------------------------
// Determinism
// ---------------------------------------------------------------------------

void test_determinism()
{
    Rig first;
    rebuild_day(first);
    Rig second;
    rebuild_day(second);
    check(!first.memory().bytes().empty() && first.memory().bytes() == second.memory().bytes(),
          "determinism: byte-identical journals across runs");
    check(first.engine().counters() == second.engine().counters(),
          "determinism: identical counters across runs");
}

// ---------------------------------------------------------------------------
// Execution circuit breaker (TPLAT-079; ADR-0004 E6, finding F2)
// ---------------------------------------------------------------------------

using BF = o::BreakerFault;
using BS = o::BreakerState;
using BE = o::BreakerError;

constexpr std::int64_t n_faults = static_cast<std::int64_t>(breaker_threshold);

void test_breaker_unit()
{
    d::ManualClock clock{at(0)};
    check(!o::ExecutionCircuitBreaker::create(breaker_config(0), clock).has_value(),
          "breaker: a zero threshold is refused");
    check(!o::ExecutionCircuitBreaker::create(breaker_config(1, -1), clock).has_value(),
          "breaker: a negative open duration is refused");
    check(o::ExecutionCircuitBreaker::create(breaker_config(1, 0), clock).has_value(),
          "breaker: a zero open duration is accepted (operator reset only)");
    auto made = o::ExecutionCircuitBreaker::create(breaker_config(), clock);
    check(made.has_value(), "breaker: created");
    if (!made) {
        return;
    }
    o::ExecutionCircuitBreaker& b = *made;
    check(b.state() == BS::CLOSED && b.allows_send() && b.consecutive_faults() == 0u &&
              b.faults() == 0u && b.trips() == 0u && b.resets() == 0u && !b.last_trip() &&
              !b.last_reset_by() && !b.last_reset_at() && b.config() == breaker_config(),
          "breaker: starts CLOSED with nothing counted");

    // Nominal: N-1 faults then a success, again and again, never trip.
    for (int round = 0; round < 3; ++round) {
        for (std::uint32_t k = 1; k < breaker_threshold; ++k) {
            check(!b.record_fault(BF::PORT_ERROR, at(k), E::VENUE_UNREACHABLE),
                  "breaker: no trip below the threshold");
        }
        check(b.consecutive_faults() == breaker_threshold - 1 && b.allows_send(),
              "breaker: N-1 consecutive faults keep it CLOSED");
        b.record_success();
        check(b.consecutive_faults() == 0u && b.state() == BS::CLOSED,
              "breaker: a success clears the consecutive count");
    }
    check(b.faults() == 3u * (breaker_threshold - 1) && b.trips() == 0u,
          "breaker: non-consecutive faults never trip");

    // Trip: exactly N consecutive faults, whatever their kind.
    check(!b.record_fault(BF::QUERY_UNAVAILABLE, at(10 * ms)) &&
              !b.record_fault(BF::QUERY_NOT_FOUND, at(11 * ms)) && b.allows_send(),
          "breaker: N-1 faults of mixed kinds keep it CLOSED");
    check(b.record_fault(BF::DISCONNECT, at(20 * ms)), "breaker: the Nth consecutive fault trips");
    check(b.state() == BS::OPEN && !b.allows_send() && b.trips() == 1u,
          "breaker: OPEN after the trip; sends refused");
    check(b.last_trip() ==
              o::BreakerTrip{BF::DISCONNECT, std::nullopt, at(20 * ms), breaker_threshold},
          "breaker: the tripping fault is recorded");

    // While OPEN: faults are counted but never trip again; a success never
    // closes it.
    check(!b.record_fault(BF::PORT_ERROR, at(30 * ms), E::ADAPTER_FAILED) && b.trips() == 1u &&
              b.consecutive_faults() == breaker_threshold + 1,
          "breaker: a fault while OPEN is counted, no second trip");
    b.record_success();
    check(b.state() == BS::OPEN && b.consecutive_faults() == breaker_threshold + 1 &&
              b.last_trip()->at == at(20 * ms),
          "breaker: a success never closes an open breaker");
    check(!b.record_fault(static_cast<BF>(o::breaker_fault_count), at(31 * ms)) &&
              b.faults() == 3u * (breaker_threshold - 1) + breaker_threshold + 2u,
          "breaker: an undefined fault value is counted (fail closed)");

    // Reset: operator only, after the cool-off, never at a reading earlier
    // than the trip.
    clock.set_time(at(20 * ms + cool_off - 1));
    check(reset_breaker(b) == BE::COOL_OFF_ACTIVE && b.state() == BS::OPEN,
          "breaker: reset refused 1 ns before the cool-off ends");
    clock.set_time(at(20 * ms - 1));
    check(reset_breaker(b) == BE::CLOCK_UNRELIABLE && b.state() == BS::OPEN,
          "breaker: reset refused at a reading earlier than the trip (backward jump)");
    check(b.resets() == 0u && !b.last_reset_by(), "breaker: refused resets change nothing");
    clock.set_time(at(20 * ms + cool_off));
    check(!reset_breaker(b).has_value(), "breaker: reset accepted when the cool-off ends");
    check(b.state() == BS::CLOSED && b.allows_send() && b.consecutive_faults() == 0u &&
              b.resets() == 1u && b.last_reset_by() == operator_id &&
              b.last_reset_at() == at(20 * ms + cool_off),
          "breaker: CLOSED by the operator, who is recorded");
    check(b.last_trip().has_value() && b.last_trip()->fault == BF::DISCONNECT,
          "breaker: the trip is kept as evidence after the reset");
    check(reset_breaker(b) == BE::NOT_OPEN && b.resets() == 1u,
          "breaker: reset refused while CLOSED");

    // After a reset it takes N new consecutive faults to trip again.
    for (std::uint32_t k = 1; k < breaker_threshold; ++k) {
        check(!b.record_fault(BF::ADAPTER_RESTART, at(2 * sec)), "breaker: re-armed, counting");
    }
    check(b.record_fault(BF::ADAPTER_RESTART, at(2 * sec)) && b.trips() == 2u &&
              b.last_trip()->at == at(2 * sec),
          "breaker: trips again after N new faults");

    // A threshold of 1 trips on the first fault.
    auto single = o::ExecutionCircuitBreaker::create(breaker_config(1, 0), clock);
    check(single && single->record_fault(BF::QUERY_NOT_FOUND, at(0)) && single->state() == BS::OPEN,
          "breaker: threshold 1 trips on the first fault");
}

void test_breaker_clock()
{
    // The clock is injected and read by reset() alone: an auto-stepping
    // clock moves only there.
    auto stepping = d::ManualClock::with_auto_step(at(0), d::Duration{1});
    check(stepping.has_value(), "breaker clock: stepping clock");
    if (!stepping) {
        return;
    }
    auto b = o::ExecutionCircuitBreaker::create(breaker_config(1, 0), *stepping);
    check(b.has_value(), "breaker clock: created");
    if (!b) {
        return;
    }
    (void)b->record_fault(BF::PORT_ERROR, at(5 * sec), E::VENUE_UNREACHABLE);
    b->record_success();
    check(stepping->peek() == at(0), "breaker clock: faults and successes never read the clock");
    // The trip is at 5 s (the caller's reading); the clock reads 0.
    check(reset_breaker(*b) == BE::CLOCK_UNRELIABLE && stepping->peek() == at(1),
          "breaker clock: reset reads the clock once and refuses a reading before the trip");

    // A forward jump past the cool-off allows the reset; it still needs the
    // operator's authority.
    d::ManualClock clock{at(0)};
    auto jumped = o::ExecutionCircuitBreaker::create(breaker_config(1, cool_off), clock);
    check(jumped && jumped->record_fault(BF::DISCONNECT, at(0)), "breaker clock: tripped at 0");
    clock.set_time(d::Timestamp{std::numeric_limits<std::int64_t>::max()});
    check(jumped && !reset_breaker(*jumped).has_value() && jumped->allows_send(),
          "breaker clock: a forward jump ends the cool-off; the operator resets");

    // An interval that does not fit in a Duration refuses the reset.
    auto wide = o::ExecutionCircuitBreaker::create(breaker_config(1, 0), clock);
    check(wide && wide->record_fault(BF::DISCONNECT,
                                     d::Timestamp{std::numeric_limits<std::int64_t>::min()}),
          "breaker clock: tripped at the earliest time");
    check(wide && reset_breaker(*wide) == BE::CLOCK_UNRELIABLE && wide->state() == BS::OPEN,
          "breaker clock: an overflowing interval refuses the reset (stays OPEN)");
}

void test_breaker_fault_classes()
{
    std::set<std::string_view> names;
    for (std::uint8_t v = 0; v < ex::execution_error_count; ++v) {
        const E e = static_cast<E>(v);
        const bool request_error = e == E::REQUEST_EXPIRED || e == E::DUPLICATE_CLIENT_ORDER_ID ||
                                   e == E::UNKNOWN_ORDER || e == E::DUPLICATE_CANCEL;
        check(o::is_adapter_fault(e) == !request_error,
              "breaker: fault class of " + std::string{ex::to_string(e)});
    }
    for (std::uint8_t v = 0; v < o::breaker_fault_count; ++v) {
        names.insert(o::to_string(static_cast<BF>(v)));
    }
    for (std::uint8_t v = 0; v < o::breaker_state_count; ++v) {
        names.insert(o::to_string(static_cast<BS>(v)));
    }
    for (std::uint8_t v = 0; v < o::breaker_error_count; ++v) {
        names.insert(o::to_string(static_cast<BE>(v)));
    }
    check(names.size() == std::size_t{o::breaker_fault_count} + o::breaker_state_count +
                              o::breaker_error_count &&
              !names.contains("INVALID"),
          "breaker: every value has a distinct name");

    // Through the engine: a request error is not counted, an adapter fault is.
    Rig rig{test_config(), breaker_config()};
    for (std::int64_t k = 1; k <= 5; ++k) {
        rig.port().fail_next_advance(E::UNKNOWN_ORDER);
        check(rig.poll_at(k * ms) == E::UNKNOWN_ORDER, "breaker classes: request error reported");
    }
    check(rig.breaker().faults() == 0u && rig.breaker().allows_send(),
          "breaker classes: request errors are not adapter faults");
    rig.port().fail_next_advance(E::ADAPTER_FAILED);
    (void)rig.poll_at(6 * ms);
    check(rig.breaker().consecutive_faults() == 1u, "breaker classes: ADAPTER_FAILED is counted");
}

// advance_to() faults trip the breaker: the engine halts through the kill
// switch (TRADING_HALTED reaches the AlertSink), refuses every request before
// the gate, and sends again only after the latch reset, the recovery path,
// and the operator's breaker reset.
void test_breaker_engine_trip()
{
    Rig rig{test_config(), breaker_config()};
    check(rig.engine().circuit_breaker() == &rig.breaker(), "engine trip: reports to its breaker");
    const auto pending = rig.approve(script_of({sig(1 * ms, T::ACK)}));  // Approved before.
    check(pending.has_value(), "engine trip: a request approved before the faults");
    if (!pending) {
        return;
    }
    check(!rig.matcher().disconnect().has_value(), "engine trip: venue down");
    for (std::int64_t k = 1; k < n_faults; ++k) {
        check(rig.poll_at(k * ms) == E::VENUE_UNREACHABLE, "engine trip: advance refused");
    }
    check(rig.breaker().state() == BS::CLOSED &&
              rig.breaker().consecutive_faults() == breaker_threshold - 1 &&
              rig.trading_state() == State::PAPER && rig.engine().triggers().empty(),
          "engine trip: N-1 faults: still CLOSED and PAPER");
    check(rig.poll_at(n_faults * ms) == E::VENUE_UNREACHABLE, "engine trip: Nth advance refused");
    check(rig.breaker().state() == BS::OPEN && rig.engine().counters().breaker_trips == 1u &&
              rig.breaker().last_trip() == o::BreakerTrip{BF::PORT_ERROR, E::VENUE_UNREACHABLE,
                                                          at(n_faults * ms), breaker_threshold},
          "engine trip: the Nth consecutive fault trips the breaker");
    check(rig.trading_state() == State::HALTED &&
              rig.engine().triggers() == std::vector<Cause>{Cause::EXECUTION_DISCONNECT},
          "engine trip: EXECUTION_DISCONNECT halts trading");
    const auto report = rig.engine().take_activation();
    check(rig.kill().is_active() && rig.kill().cause() == Cause::EXECUTION_DISCONNECT &&
              rig.kill().source() == ks::ActivationSource::FAIL_CLOSED_TRIGGER && report &&
              report->transition.to == d::GlobalTradingState::HALTED,
          "engine trip: through the kill-switch latch (TPLAT-068)");

    // The halt reaches the observability plane's AlertSink.
    obs::RecordingAlertSink sink;
    const auto obs_config =
        obs::ObservabilityConfig::create(d::Duration{sec}, d::Duration{2 * sec});
    check(obs_config.has_value(), "engine trip: observability config");
    if (report && obs_config) {
        obs::ObservabilityCollector collector{*obs_config, &sink};
        collector.observe(report->transition);
    }
    const bool alerted =
        std::any_of(sink.alerts().begin(), sink.alerts().end(), [](const obs::Alert& alert) {
            return alert.kind == obs::AlertKind::TRADING_HALTED &&
                   alert.severity == obs::AlertSeverity::CRITICAL &&
                   alert.cause == Cause::EXECUTION_DISCONNECT;
        });
    check(alerted, "engine trip: a CRITICAL TRADING_HALTED alert (EXECUTION_DISCONNECT)");

    // Fail closed: refused before the gate; no order, no send, no record.
    const std::size_t held = rig.engine().order_count();
    const std::uint64_t submits = rig.port().submits();
    const std::size_t records = rig.records().size();
    const auto refused = rig.engine().send_request(*pending);
    check(refused.status == Status::CIRCUIT_OPEN && !refused.gate &&
              rig.engine().order_count() == held && rig.port().submits() == submits &&
              rig.records().size() == records && rig.engine().counters().breaker_refusals == 1u,
          "engine trip: CIRCUIT_OPEN before the gate; nothing created, sent, or journaled");

    // The latch reset and the recovery path do not close the breaker.
    check(!rig.matcher().reconnect().has_value(), "engine recovery: venue back");
    check(!rig.reset_latch().has_value(), "engine recovery: latch reset");
    (void)rig.recover();
    check(is_match(rig.reconcile()), "engine recovery: MATCH");
    (void)rig.enable();
    check(rig.trading_state() == State::PAPER, "engine recovery: PAPER again");
    const auto fresh = rig.approve(script_of({sig(1 * ms, T::ACK)}));
    check(fresh.has_value(), "engine recovery: a new request approved");
    if (!fresh) {
        return;
    }
    check(rig.engine().send_request(*fresh).status == Status::CIRCUIT_OPEN &&
              rig.port().submits() == submits && rig.engine().counters().breaker_refusals == 2u,
          "engine recovery: still CIRCUIT_OPEN until the operator closes the breaker");

    // The operator closes it once the cool-off has passed.
    rig.set_time(n_faults * ms + cool_off - 1);
    check(rig.reset_breaker() == BE::COOL_OFF_ACTIVE && !rig.breaker().allows_send(),
          "engine recovery: breaker reset refused before the cool-off ends");
    rig.set_time(n_faults * ms + cool_off);
    check(!rig.reset_breaker().has_value() && rig.breaker().allows_send() &&
              rig.breaker().last_reset_by() == operator_id,
          "engine recovery: the operator closes the breaker");
    const auto sent = rig.engine().send_request(*fresh);
    check(sent.status == Status::SENT && rig.port().submits() == submits + 1u,
          "engine recovery: sends again once the breaker is closed");
}

// Port refusals of requests and cancels count; a success clears the count;
// an empty event batch is neutral.
void test_breaker_engine_calls()
{
    {
        Rig rig{test_config(), breaker_config()};
        std::vector<d::ExecutionRequest> requests;
        for (std::uint32_t k = 0; k <= breaker_threshold; ++k) {
            const auto request = rig.approve(script_of({sig(1 * ms, T::ACK)}));
            if (request) {
                requests.push_back(*request);
            }
        }
        check(requests.size() == breaker_threshold + 1u, "engine sends: requests approved");
        if (requests.size() != breaker_threshold + 1u) {
            return;
        }
        check(!rig.matcher().disconnect().has_value(), "engine sends: venue down");
        for (std::uint32_t k = 0; k < breaker_threshold; ++k) {
            const auto result = rig.engine().send_request(requests[k]);
            check(result.status == Status::NOT_SENT && result.gate &&
                      result.gate->port_error == E::VENUE_UNREACHABLE,
                  "engine sends: refused by the port");
        }
        check(rig.breaker().state() == BS::OPEN && rig.breaker().last_trip() &&
                  rig.breaker().last_trip()->fault == BF::PORT_ERROR &&
                  rig.trading_state() == State::HALTED &&
                  rig.engine().triggers() == std::vector<Cause>{Cause::EXECUTION_DISCONNECT},
              "engine sends: N refused sends trip and halt");
        check(rig.engine().send_request(requests[breaker_threshold]).status ==
                      Status::CIRCUIT_OPEN &&
                  rig.port().submits() == breaker_threshold,
              "engine sends: nothing more reaches the port");
    }
    {
        Rig rig{test_config(), breaker_config()};
        check(!rig.matcher().disconnect().has_value(), "engine success: venue down");
        for (std::int64_t k = 1; k < n_faults; ++k) {
            (void)rig.poll_at(k * ms);
        }
        check(rig.breaker().consecutive_faults() == breaker_threshold - 1,
              "engine success: N-1 faults");
        check(!rig.matcher().reconnect().has_value(), "engine success: venue back");
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        check(rig.breaker().consecutive_faults() == 0u,
              "engine success: a request the port took clears the count");
        (void)rig.poll_at(n_faults * ms);
        check(rig.state(id) == S::ACKNOWLEDGED, "engine success: acknowledged");
        check(!rig.matcher().disconnect().has_value(), "engine success: venue down again");
        for (std::int64_t k = 1; k < n_faults; ++k) {
            (void)rig.poll_at((n_faults + k) * ms);
        }
        check(rig.breaker().consecutive_faults() == breaker_threshold - 1 &&
                  rig.breaker().allows_send() && rig.trading_state() == State::PAPER,
              "engine success: N-1 faults, a success, N-1 faults: never tripped");
        check(!rig.matcher().reconnect().has_value(), "engine success: venue back again");
        (void)rig.poll_at(2 * n_faults * ms);
        check(rig.breaker().consecutive_faults() == breaker_threshold - 1,
              "engine success: an empty event batch is neutral");
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value() &&
                  rig.breaker().consecutive_faults() == 0u,
              "engine success: a cancel the port took clears the count");
        check(rig.breaker().trips() == 0u, "engine success: no trip");
    }
    {
        Rig rig{test_config(), breaker_config()};
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}));
        (void)rig.poll_at(1 * ms);
        check(rig.state(id) == S::ACKNOWLEDGED, "engine cancels: acknowledged");
        check(!rig.matcher().disconnect().has_value(), "engine cancels: venue down");
        for (std::uint32_t k = 1; k < breaker_threshold; ++k) {
            check(rig.engine().request_cancel(d::OrderId{id}) == o::OrderCallError::PORT_REFUSED,
                  "engine cancels: refused by the port");
        }
        check(rig.breaker().consecutive_faults() == breaker_threshold - 1 &&
                  rig.breaker().allows_send(),
              "engine cancels: N-1 refused cancels counted");
        check(rig.engine().request_cancel(d::OrderId{id}) == o::OrderCallError::PORT_REFUSED &&
                  rig.breaker().state() == BS::OPEN && rig.trading_state() == State::HALTED,
              "engine cancels: the Nth refused cancel trips and halts");
    }
}

// Query faults: UNAVAILABLE answers and a NOT_FOUND applied after
// not_found_window (finding F2) count; NOT_FOUND inside the window (the
// expected visibility lag) does not; a FOUND answer applied clears the count.
void test_breaker_engine_queries()
{
    {
        Rig rig{test_config(), breaker_config(1, 0)};
        const auto id = rig.place(script_of({}, std::nullopt, ad::SubmitFate::REQUEST_LOST));
        (void)rig.poll_at(send_window);
        (void)rig.poll_at(send_window + backoff);
        (void)rig.poll_at(send_window + 2 * backoff);
        check(rig.state(id) == S::SUBMITTED_UNKNOWN && rig.queries().calls() == 3u &&
                  rig.breaker().faults() == 0u && rig.breaker().allows_send(),
              "F2: NOT_FOUND inside the window is not a fault");
        (void)rig.poll_at(not_found_window);
        check(rig.state(id) == S::RECONCILIATION_REQUIRED && rig.breaker().state() == BS::OPEN &&
                  rig.breaker().last_trip() ==
                      o::BreakerTrip{BF::QUERY_NOT_FOUND, std::nullopt, at(not_found_window), 1u} &&
                  rig.engine().counters().breaker_trips == 1u,
              "F2: NOT_FOUND applied after the window is a fault (threshold 1 trips)");
    }
    {
        Rig rig{test_config(), breaker_config()};
        auto sc = script_of({sig(1 * ms, T::SEND_UNKNOWN)});
        sc.on_query =
            std::vector<ad::ScriptedQuery>(max_attempts, ad::ScriptedQuery::of(QF::UNAVAILABLE));
        const auto id = rig.place(sc);
        (void)rig.poll_at(1 * ms);
        check(rig.breaker().consecutive_faults() == 1u, "unavailable: the first answer counted");
        for (std::int64_t k = 1; k < n_faults; ++k) {
            (void)rig.poll_at(1 * ms + k * backoff);
        }
        check(rig.breaker().state() == BS::OPEN && rig.breaker().last_trip() &&
                  rig.breaker().last_trip()->fault == BF::QUERY_UNAVAILABLE &&
                  rig.state(id) == S::SUBMITTED_UNKNOWN,
              "unavailable: N unavailable answers trip");
    }
    {
        Rig rig{test_config(), breaker_config()};
        auto sc = script_of({sig(10 * ms, T::SEND_UNKNOWN)});
        sc.on_query = {ad::ScriptedQuery::stale(d::Duration{answer_max_age + 1})};
        const auto id = rig.place(sc);
        (void)rig.poll_at(10 * ms);
        check(rig.state(id) == S::SUBMITTED_UNKNOWN && rig.breaker().consecutive_faults() == 0u,
              "found: a stale answer is neutral");
        rig.port().fail_next_advance(E::VENUE_UNREACHABLE);
        (void)rig.poll_at(10 * ms + backoff);
        check(rig.state(id) == S::ACKNOWLEDGED && rig.breaker().faults() == 1u &&
                  rig.breaker().consecutive_faults() == 0u,
              "found: a FOUND answer applied clears the count");
    }
}

// Disconnects and adapter restarts count. A trip while trading is already
// halted keeps the breaker open without a second activation.
void test_breaker_connection_events()
{
    Rig rig{test_config(), breaker_config()};
    rig.engine().on_disconnect();
    check(rig.breaker().consecutive_faults() == 1u && rig.breaker().allows_send() &&
              rig.trading_state() == State::HALTED,
          "breaker connection: a disconnect is counted (and halts as before)");
    rig.engine().on_adapter_restart();
    check(rig.breaker().consecutive_faults() == 2u && rig.breaker().allows_send(),
          "breaker connection: an adapter restart is counted");
    rig.engine().on_disconnect();
    check(rig.breaker().state() == BS::OPEN && rig.engine().counters().breaker_trips == 1u &&
              rig.engine().triggers() == std::vector<Cause>{Cause::EXECUTION_DISCONNECT},
          "breaker connection: the Nth trips; no second activation while halted");
}

// An engine without a breaker behaves as before TPLAT-079.
void test_breaker_absent()
{
    Rig rig;
    check(rig.engine().circuit_breaker() == nullptr, "no breaker: none attached");
    check(!rig.matcher().disconnect().has_value(), "no breaker: venue down");
    for (std::int64_t k = 1; k <= 3 * n_faults; ++k) {
        check(rig.poll_at(k * ms) == E::VENUE_UNREACHABLE, "no breaker: advance refused");
    }
    check(rig.trading_state() == State::PAPER && rig.engine().triggers().empty() &&
              rig.engine().counters().breaker_trips == 0u,
          "no breaker: port faults alone never halt");
    check(!rig.matcher().reconnect().has_value(), "no breaker: venue back");
    (void)rig.place(script_of({sig(1 * ms, T::ACK)}));
}

void breaker_day(Rig& rig)
{
    const auto pending = rig.approve(script_of({sig(1 * ms, T::ACK)}));
    (void)rig.matcher().disconnect();
    for (std::int64_t k = 1; k <= n_faults; ++k) {
        (void)rig.poll_at(k * ms);
    }
    if (pending) {
        (void)rig.engine().send_request(*pending);
    }
    (void)rig.matcher().reconnect();
    (void)rig.reset_latch();
    (void)rig.recover();
    (void)rig.reconcile();
    (void)rig.enable();
    rig.set_time(n_faults * ms + cool_off);
    (void)rig.reset_breaker();
    (void)rig.place(script_of({sig(1 * ms, T::ACK)}));
    (void)rig.poll_at(n_faults * ms + cool_off + 1 * ms);
}

void test_breaker_determinism()
{
    Rig first{test_config(), breaker_config()};
    breaker_day(first);
    Rig second{test_config(), breaker_config()};
    breaker_day(second);
    check(!first.memory().bytes().empty() && first.memory().bytes() == second.memory().bytes(),
          "breaker determinism: byte-identical journals across runs");
    check(first.engine().counters() == second.engine().counters() &&
              first.breaker().last_trip() == second.breaker().last_trip() &&
              first.breaker().faults() == second.breaker().faults() &&
              first.breaker().resets() == 1u && second.breaker().resets() == 1u,
          "breaker determinism: identical counters and breaker evidence across runs");
}

// ---------------------------------------------------------------------------
// Rejected cancel (TPLAT-080; ADR-0004 E6, finding F3, Q08)
// ---------------------------------------------------------------------------

std::vector<ad::ScriptedEvent> reject_cancel()
{
    return std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_REJECTED)};
}

// Answers may be as old as a second, so that one can describe a time before
// the cancel was sent and still be fresh.
o::OrchestrationConfig long_answer_config()
{
    o::OrchestrationConfig c = test_config();
    c.query_answer_max_age = d::Duration{sec};
    return c;
}

o::OrderQueryAnswer found(std::int64_t as_of, S state, std::int64_t filled)
{
    return o::OrderQueryAnswer{o::QueryStatus::FOUND, at(as_of), state, d::Quantity{filled}};
}

// The journal rebuilds exactly the engine's orders and de-duplication memory
// (the TPLAT-080 rows replay).
void check_rebuilds(Rig& rig, const std::string& what)
{
    const auto rebuilt =
        o::rebuild_from_journal(rig.records(), orchestration_source, fill_capacity);
    const auto* state = std::get_if<o::RebuiltState>(&rebuilt);
    bool same = state != nullptr && state->orders.size() == rig.engine().order_count() &&
                state->deduplicator == rig.engine().deduplicator();
    if (state != nullptr) {
        for (const auto& [id, machine] : state->orders) {
            const d::OrderStateMachine* held = rig.engine().order(d::OrderId{id});
            same = same && held != nullptr && *held == machine;
        }
    }
    check(same, what + ": the journal rebuilds the engine's orders");
}

// Every fill delivered so far, once per venue fill identifier, in delivery
// order.
std::vector<d::OrderEvent> distinct_fills(Rig& rig)
{
    std::vector<d::OrderEvent> out;
    for (const d::OrderEvent& e : rig.port().delivered()) {
        if (d::is_fill(e.type()) &&
            std::none_of(out.begin(), out.end(), [&](const d::OrderEvent& seen) {
                return seen.venue_fill_id() == e.venue_fill_id();
            })) {
            out.push_back(e);
        }
    }
    return out;
}

// The venue rejects the cancel and still holds the order working: no fill
// comes, so once cancel_window has passed the engine queries the venue, which
// answers working. The order goes back to ACKNOWLEDGED; nothing is halted.
void test_cancel_reject_found_working()
{
    Rig rig;
    const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}, reject_cancel()));
    (void)rig.poll_at(1 * ms);
    rig.set_time(2 * ms);
    check(!rig.engine().request_cancel(d::OrderId{id}).has_value(), "F3 working: cancel sent");
    (void)rig.poll_at(3 * ms);
    check(rig.state(id) == S::CANCEL_PENDING && rig.machine(id).cancel_rejected_as_filled(),
          "F3 working: the rejection waits for a fill in CANCEL_PENDING");
    (void)rig.poll_at(2 * ms + cancel_window - 1);
    check(rig.state(id) == S::CANCEL_PENDING && rig.queries().calls() == 0u &&
              rig.engine().counters().cancel_reject_checks == 0u,
          "F3 working: no query before the cancel window");
    (void)rig.poll_at(2 * ms + cancel_window);
    const o::EngineCounters& c = rig.engine().counters();
    check(rig.state(id) == S::ACKNOWLEDGED && rig.queries().calls() == 1u &&
              c.cancel_reject_checks == 1u && c.cancel_rejects_resolved == 1u &&
              c.query_answers_applied == 1u && c.cancel_timeouts == 0u,
          "F3 working: one query at the window finds it working: ACKNOWLEDGED");
    check(rig.trading_state() == State::PAPER && rig.engine().triggers().empty() &&
              !rig.kill().is_active() && rig.engine().unresolved_count() == 0u,
          "F3 working: nothing halted, nothing unresolved");
    check(events_of(journaled_transitions(rig.records(), id)) ==
              std::vector<TE>{TE::RMS_APPROVE, TE::SEND_ACCEPTED, TE::ACK, TE::CANCEL_APPROVED,
                              TE::CANCEL_SENT, TE::CANCEL_REJECTED_FILLED, TE::QUERY_FOUND_WORKING},
          "F3 working: every transition journaled");
    check(rig.kill().working_order_count() == 1u && rig.kill().cancels_sent_count() == 0u,
          "F3 working: still a working order in the kill switch");
    (void)rig.poll_at(2 * ms + cancel_window + 10 * backoff);
    check(rig.state(id) == S::ACKNOWLEDGED && rig.queries().calls() == 1u,
          "F3 working: no further query");
    check_rebuilds(rig, "F3 working");
    const auto next = rig.place(script_of({sig(1 * ms, T::ACK)}));
    check(next == id + 1u, "F3 working: trading goes on: the next order is sent");
}

// The venue rejects the cancel because the order filled. The fill arrives
// (and is redelivered) within cancel_window: it is applied once through the
// de-duplication, the order is FILLED, and nothing is queried. A fill
// delivered after the window: the query answers FILLED, which is not used,
// and the late fill then settles the order.
void test_cancel_reject_then_fill()
{
    {
        Rig rig;
        const auto id = rig.place(script_of(
            {sig(1 * ms, T::ACK), fill(4 * ms, T::FULL_FILL, order_qty)}, reject_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value(), "F3 filled: cancel sent");
        (void)rig.poll_at(3 * ms);
        (void)rig.poll_at(4 * ms);
        check(rig.state(id) == S::FILLED && rig.filled(id) == order_qty,
              "F3 filled: the fill settles the rejected cancel: FILLED");
        for (const d::OrderEvent& e : distinct_fills(rig)) {
            rig.port().deliver(e);
        }
        (void)rig.poll_at(5 * ms);
        (void)rig.poll_at(2 * ms + cancel_window +
                          static_cast<std::int64_t>(max_attempts) * backoff);
        const o::EngineCounters& c = rig.engine().counters();
        check(rig.state(id) == S::FILLED && rig.filled(id) == order_qty &&
                  c.duplicates_suppressed == 1u,
              "F3 filled: the redelivered fill is suppressed");
        check(c.cancel_reject_checks == 0u && c.cancel_timeouts == 0u &&
                  rig.queries().calls() == 0u && rig.trading_state() == State::PAPER &&
                  rig.engine().triggers().empty() && rig.kill().working_order_count() == 0u,
              "F3 filled: no query, no timeout, no halt; deregistered");
    }
    {
        Rig rig;
        const auto id = rig.place(adversarial(
            script_of({sig(1 * ms, T::ACK),
                       fill(4 * ms, T::FULL_FILL, order_qty).lagged(d::Duration{40 * ms})},
                      reject_cancel())));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value(),
              "F3 late fill: cancel sent");
        (void)rig.poll_at(3 * ms);
        (void)rig.poll_at(2 * ms + cancel_window);
        (void)rig.poll_at(2 * ms + cancel_window + backoff);
        check(rig.state(id) == S::CANCEL_PENDING && rig.queries().calls() == 2u &&
                  rig.engine().counters().query_answers_unusable == 2u,
              "F3 late fill: a FILLED answer is not used; still waiting for the fill");
        (void)rig.poll_at(44 * ms);
        check(rig.state(id) == S::FILLED && rig.filled(id) == order_qty,
              "F3 late fill: the fill settles it: FILLED");
        (void)rig.poll_at(2 * ms + cancel_window +
                          static_cast<std::int64_t>(max_attempts) * backoff);
        const o::EngineCounters& c = rig.engine().counters();
        check(rig.queries().calls() == 2u && c.cancel_timeouts == 0u &&
                  c.cancel_rejects_resolved == 0u && rig.trading_state() == State::PAPER &&
                  rig.engine().triggers().empty(),
              "F3 late fill: no further query, no timeout, no halt");
        check_rebuilds(rig, "F3 late fill");
    }
    {
        // A partial fill arrives while the check is retrying (CANCEL_PENDING
        // to CANCEL_PENDING): the check goes on, it is not restarted.
        Rig rig;
        const auto id = rig.place(adversarial(script_of(
            {sig(1 * ms, T::ACK), fill(4 * ms, T::PARTIAL_FILL, 4).lagged(d::Duration{30 * ms})},
            reject_cancel())));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value(),
              "F3 race fill: cancel sent");
        (void)rig.poll_at(3 * ms);
        rig.queries().queue(id, o::OrderQueryAnswer{o::QueryStatus::UNAVAILABLE,
                                                    at(2 * ms + cancel_window), std::nullopt,
                                                    d::Quantity{0}});
        (void)rig.poll_at(2 * ms + cancel_window);
        (void)rig.poll_at(34 * ms);
        check(rig.state(id) == S::CANCEL_PENDING && rig.filled(id) == 4 &&
                  rig.machine(id).cancel_rejected_as_filled(),
              "F3 race fill: the partial fill is applied in CANCEL_PENDING");
        (void)rig.poll_at(2 * ms + cancel_window + backoff);
        const o::EngineCounters& c = rig.engine().counters();
        check(rig.state(id) == S::PARTIALLY_FILLED && rig.filled(id) == 4 &&
                  c.cancel_reject_checks == 1u && rig.queries().calls() == 2u &&
                  c.cancel_rejects_resolved == 1u && rig.trading_state() == State::PAPER,
              "F3 race fill: one check; the venue's 4 matches: PARTIALLY_FILLED");
    }
    {
        // Two rejected cancels of one order: the second check gets the full
        // max_query_attempts, whatever the first one used. (The simulated
        // venue takes one cancel per order, so the port takes the second one
        // and the test delivers its rejection.)
        Rig rig;
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}, reject_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value(),
              "F3 attempts: first cancel sent");
        (void)rig.poll_at(3 * ms);
        rig.queries().queue(id, o::OrderQueryAnswer{o::QueryStatus::UNAVAILABLE,
                                                    at(2 * ms + cancel_window), std::nullopt,
                                                    d::Quantity{0}});
        (void)rig.poll_at(2 * ms + cancel_window);
        (void)rig.poll_at(2 * ms + cancel_window + backoff);
        check(rig.state(id) == S::ACKNOWLEDGED && rig.queries().calls() == 2u,
              "F3 attempts: the first check found it working at its second answer");
        rig.port().take_cancels();
        rig.set_time(40 * ms);
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value() &&
                  rig.state(id) == S::CANCEL_PENDING,
              "F3 attempts: second cancel sent");
        rig.port().deliver(event_of(T::CANCEL_REJECTED, 0, std::nullopt, id, 77));
        (void)rig.poll_at(41 * ms);
        check(rig.machine(id).cancel_rejected_as_filled(), "F3 attempts: second cancel rejected");
        const std::int64_t first_query = 40 * ms + cancel_window;
        for (std::uint32_t k = 0; k + 1u < max_attempts; ++k) {
            rig.queries().queue(
                id, o::OrderQueryAnswer{o::QueryStatus::UNAVAILABLE,
                                        at(first_query + static_cast<std::int64_t>(k) * backoff),
                                        std::nullopt, d::Quantity{0}});
        }
        for (std::uint32_t k = 0; k < max_attempts; ++k) {
            (void)rig.poll_at(first_query + static_cast<std::int64_t>(k) * backoff);
        }
        const o::EngineCounters& c = rig.engine().counters();
        check(rig.state(id) == S::ACKNOWLEDGED && c.cancel_timeouts == 0u &&
                  c.cancel_reject_checks == 2u && c.cancel_rejects_resolved == 2u &&
                  rig.trading_state() == State::PAPER,
              "F3 attempts: the last of max_query_attempts answers finds it working");
    }
}

// Answers the check cannot use: one describing a time before the cancel was
// sent, FILLED, REJECTED, NOT_FOUND (even after not_found_window), stale, and
// UNAVAILABLE. They are retried with the backoff; after max_query_attempts
// the order takes CANCEL_TIMEOUT, as before TPLAT-080, and fails closed.
void test_cancel_reject_unusable_answers()
{
    const auto drive = [](Rig& rig) {
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}, reject_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value(), "F3 unusable: cancel sent");
        (void)rig.poll_at(3 * ms);
        return id;
    };
    const std::int64_t first_query = 2 * ms + cancel_window;
    {
        Rig rig{long_answer_config()};
        const auto id = drive(rig);
        rig.queries().queue(id, found(2 * ms - 1, S::ACKNOWLEDGED, 0));
        rig.queries().queue(id, found(first_query + backoff, S::FILLED, order_qty));
        rig.queries().queue(id, found(first_query + 2 * backoff, S::REJECTED, 0));
        rig.queries().queue(id, o::OrderQueryAnswer{o::QueryStatus::NOT_FOUND,
                                                    at(first_query + 3 * backoff), std::nullopt,
                                                    d::Quantity{0}});
        check(first_query + 3 * backoff >= not_found_window,
              "F3 unusable: the last answer comes after not_found_window");
        for (std::uint32_t k = 0; k < max_attempts; ++k) {
            (void)rig.poll_at(first_query + static_cast<std::int64_t>(k) * backoff);
            if (k + 1u < max_attempts) {
                check(rig.state(id) == S::CANCEL_PENDING,
                      "F3 unusable: still pending after answer " + std::to_string(k + 1u));
            }
        }
        const o::EngineCounters& c = rig.engine().counters();
        check(rig.state(id) == S::RECONCILIATION_REQUIRED && c.cancel_timeouts == 1u &&
                  c.cancel_reject_checks == 1u && c.query_answers_unusable == max_attempts &&
                  c.query_answers_applied == 0u && c.cancel_rejects_resolved == 0u,
              "F3 unusable: after max_query_attempts unusable answers, CANCEL_TIMEOUT");
        check(rig.trading_state() == State::HALTED &&
                  rig.engine().triggers() == std::vector<Cause>{Cause::ORDER_STATE_UNKNOWN},
              "F3 unusable: fails closed as before TPLAT-080 (ORDER_STATE_UNKNOWN)");
        check(events_of(journaled_transitions(rig.records(), id)).back() == TE::CANCEL_TIMEOUT,
              "F3 unusable: the timeout is journaled");
        check_rebuilds(rig, "F3 unusable");
    }
    {
        // An answer as of the cancel's own send time is usable.
        Rig rig{long_answer_config()};
        const auto id = drive(rig);
        rig.queries().queue(id, found(2 * ms, S::ACKNOWLEDGED, 0));
        (void)rig.poll_at(first_query);
        check(rig.state(id) == S::ACKNOWLEDGED &&
                  rig.engine().counters().cancel_rejects_resolved == 1u &&
                  rig.trading_state() == State::PAPER,
              "F3 unusable: an answer as of the cancel's send time is used");
    }
    {
        // Stale, then unavailable: retried with the backoff, then the venue
        // answers working.
        Rig rig;
        const auto id = drive(rig);
        rig.queries().queue(id, found(first_query - answer_max_age - 1, S::ACKNOWLEDGED, 0));
        rig.queries().queue(id, o::OrderQueryAnswer{o::QueryStatus::UNAVAILABLE,
                                                    at(first_query + backoff), std::nullopt,
                                                    d::Quantity{0}});
        (void)rig.poll_at(first_query);
        (void)rig.poll_at(first_query + backoff - 1);
        check(rig.state(id) == S::CANCEL_PENDING && rig.queries().calls() == 1u,
              "F3 stale: not used; no query before the backoff");
        (void)rig.poll_at(first_query + backoff);
        check(rig.state(id) == S::CANCEL_PENDING && rig.queries().calls() == 2u,
              "F3 stale: unavailable at the backoff; still pending");
        (void)rig.poll_at(first_query + 2 * backoff);
        const o::EngineCounters& c = rig.engine().counters();
        check(rig.state(id) == S::ACKNOWLEDGED && c.query_answers_unusable == 2u &&
                  c.cancel_rejects_resolved == 1u && c.cancel_timeouts == 0u &&
                  rig.trading_state() == State::PAPER,
              "F3 stale: the third answer finds it working");
    }
}

// A working answer must carry exactly the quantity already applied: a fill
// the engine has not seen, or less than it applied, fails closed.
void test_cancel_reject_quantity()
{
    for (const std::int64_t reported : {4, 6, 3}) {
        const std::string tag = "F3 quantity " + std::to_string(reported) + ": ";
        Rig rig;
        const auto id = rig.place(
            script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4)}, reject_cancel()));
        (void)rig.poll_at(2 * ms);
        rig.set_time(3 * ms);
        check(!rig.engine().request_cancel(d::OrderId{id}).has_value() &&
                  rig.state(id) == S::CANCEL_PENDING,
              tag + "cancel of a partially filled order sent");
        (void)rig.poll_at(4 * ms);
        rig.queries().queue(id, found(3 * ms + cancel_window, S::PARTIALLY_FILLED, reported));
        (void)rig.poll_at(3 * ms + cancel_window);
        const o::EngineCounters& c = rig.engine().counters();
        if (reported == 4) {
            check(rig.state(id) == S::PARTIALLY_FILLED && rig.filled(id) == 4 &&
                      c.cancel_rejects_resolved == 1u && rig.trading_state() == State::PAPER,
                  tag + "the applied quantity: back to PARTIALLY_FILLED");
            continue;
        }
        const auto transitions = journaled_transitions(rig.records(), id);
        check(rig.state(id) == S::RECONCILIATION_REQUIRED && rig.filled(id) == 4 &&
                  c.cancel_rejects_resolved == 0u && c.query_answers_applied == 1u &&
                  !transitions.empty() &&
                  transitions.back().invalid_reason ==
                      (reported > 4 ? d::InvalidTransitionReason::REPORTED_QUANTITY_MISMATCH
                                    : d::InvalidTransitionReason::FILLED_QUANTITY_DECREASED),
              tag + "another quantity is an invalid transition, nothing applied");
        check(rig.trading_state() == State::HALTED &&
                  rig.engine().triggers() == std::vector<Cause>{Cause::INVALID_ORDER_TRANSITION},
              tag + "fails closed (INVALID_ORDER_TRANSITION)");
    }
}

// The kill switch's cancels not yet sent go out through the engine after a
// reconnect, and its applied summary moves the orders (TPLAT-080).
void test_kill_switch_cancel_resend()
{
    {
        // The venue is down when the operator trips the kill switch.
        Rig rig;
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.matcher().disconnect().has_value(), "resend: venue down");
        const ks::ActivationReport report =
            rig.kill().activate_by_operator(operator_id, "resend test", rig.trading());
        check(report.cancels.sent == 0u && report.cancels.failures.size() == 1u &&
                  report.cancels.failures[0].error == E::VENUE_UNREACHABLE,
              "resend: the cancel fails while disconnected");
        rig.engine().apply_cancel_summary(report.cancels);
        check(rig.state(id) == S::ACKNOWLEDGED, "resend: a failed cancel is not applied");
        rig.set_time(3 * ms);
        check(!rig.matcher().reconnect().has_value(), "resend: venue back");
        const auto resent = rig.engine().request_kill_switch_cancels();
        check(resent && resent->sent == 1u &&
                  resent->sent_orders == std::vector<d::OrderId>{d::OrderId{id}} &&
                  rig.state(id) == S::CANCEL_PENDING,
              "resend: sent after the reconnect and applied: CANCEL_PENDING");
        (void)rig.poll_at(4 * ms);
        check(rig.state(id) == S::CANCELLED && rig.kill().working_order_count() == 0u,
              "resend: CANCELLED and deregistered");
        const std::uint64_t cancels = rig.port().cancels();
        const auto none = rig.engine().request_kill_switch_cancels();
        check(none && none->sent == 0u && none->failures.empty() && rig.port().cancels() == cancels,
              "resend: nothing left to send");
    }
    {
        // The engine saw the disconnect: the order is unresolved. The resent
        // cancel reaches the venue; reconciliation settles the order.
        Rig rig;
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.matcher().disconnect().has_value(), "resend after disconnect: venue down");
        rig.engine().on_disconnect();
        const auto activation = rig.engine().take_activation();
        check(rig.state(id) == S::RECONCILIATION_REQUIRED && activation &&
                  activation->cancels.failures.size() == 1u,
              "resend after disconnect: unresolved; the halt's cancel failed");
        rig.set_time(3 * ms);
        check(!rig.matcher().reconnect().has_value(), "resend after disconnect: venue back");
        const auto resent = rig.engine().request_kill_switch_cancels();
        check(resent && resent->sent == 1u && rig.state(id) == S::RECONCILIATION_REQUIRED,
              "resend after disconnect: sent; the order stays unresolved");
        (void)rig.poll_at(4 * ms);
        check(rig.state(id) == S::RECONCILIATION_REQUIRED &&
                  rig.engine().counters().fail_closed_triggers == 1u,
              "resend after disconnect: the confirmation does not settle it");
        rig.set_time(5 * ms);
        check(!rig.reset_latch().has_value(), "resend after disconnect: latch reset");
        (void)rig.recover();
        check(rig.resolve() == 1u && rig.state(id) == S::CANCELLED,
              "resend after disconnect: reconciliation settles it CANCELLED");
        check(is_match(rig.reconcile()), "resend after disconnect: MATCH");
    }
    {
        // The kill switch's cancel of an in-flight order was sent, and the
        // query finds the order working before the venue applies the cancel:
        // that cancel was not rejected, so it is never sent again.
        Rig rig;
        const auto id = rig.place(
            script_of({sig(1 * ms, T::ACK)}, confirm_cancel(), ad::SubmitFate::RESPONSES_LOST));
        rig.set_time(2 * ms);
        const ks::ActivationReport report =
            rig.kill().activate_by_operator(operator_id, "in flight", rig.trading());
        check(report.cancels.in_flight_sent == std::vector<d::OrderId>{d::OrderId{id}},
              "resend, in flight: its cancel was sent");
        rig.engine().apply_cancel_summary(report.cancels);
        (void)rig.poll_at(2 * ms);
        check(rig.state(id) == S::ACKNOWLEDGED, "resend, in flight: found working by the query");
        const std::uint64_t cancels = rig.port().cancels();
        const auto again = rig.engine().request_kill_switch_cancels();
        check(again && again->sent == 0u && again->failures.empty() &&
                  rig.port().cancels() == cancels,
              "resend, in flight: the sent cancel is not sent again");
    }
    {
        // A partial fill races the kill switch's cancel (CANCEL_PENDING to
        // CANCEL_PENDING): the cancel is still pending, never sent again.
        Rig rig;
        const auto id =
            rig.place(script_of({sig(1 * ms, T::ACK), fill(3 * ms, T::PARTIAL_FILL, 4)},
                                std::vector<ad::ScriptedEvent>{sig(3 * ms, T::CANCEL_CONFIRMED)}));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        const ks::ActivationReport report =
            rig.kill().activate_by_operator(operator_id, "race", rig.trading());
        rig.engine().apply_cancel_summary(report.cancels);
        (void)rig.poll_at(3 * ms);
        check(rig.state(id) == S::CANCEL_PENDING && rig.filled(id) == 4,
              "resend, race fill: the fill is applied in CANCEL_PENDING");
        const std::uint64_t cancels = rig.port().cancels();
        const auto again = rig.engine().request_kill_switch_cancels();
        check(again && again->sent == 0u && rig.port().cancels() == cancels,
              "resend, race fill: the pending cancel is not sent again");
        (void)rig.poll_at(5 * ms);
        check(rig.state(id) == S::CANCELLED && rig.filled(id) == 4,
              "resend, race fill: CANCELLED with the fill kept");
    }
    {
        Rig rig;
        (void)rig.poll_at(5 * ms);
        rig.set_time(4 * ms);
        const std::uint64_t cancels = rig.port().cancels();
        check(!rig.engine().request_kill_switch_cancels().has_value() &&
                  rig.engine().clock_regressed() && rig.port().cancels() == cancels,
              "resend: nothing sent once the clock went backward");
    }
}

// ---------------------------------------------------------------------------
// Venue rate limiter and cancel budget (TPLAT-081; ADR-0004 E6, Q03)
// ---------------------------------------------------------------------------

void test_limiter_unit()
{
    const auto refused = [](const o::RateLimitConfig& c) {
        return !o::VenueRateLimiter::create(c).has_value();
    };
    check(refused(rate_config(3, 1, 10, 100, 0)) && refused(rate_config(3, 1, 10, 100, -1)),
          "limiter: the window must be positive");
    check(refused(rate_config(3, 1, 10, 100, rate_window, 0)) &&
              refused(rate_config(3, 1, 10, 100, rate_window, -1)),
          "limiter: the cancel retry backoff must be positive");
    check(refused(rate_config(0, 0)) && refused(rate_config(3, 1, 0)) &&
              refused(rate_config(3, 1, 10, 0)),
          "limiter: order calls, queries, and the cancel budget are at least 1");
    check(refused(rate_config(3, 3)) && refused(rate_config(3, 4)),
          "limiter: the cancel headroom is below the order calls");
    check(o::VenueRateLimiter::create(rate_config(3, 2)).has_value() &&
              o::VenueRateLimiter::create(rate_config(1, 0, 1, 1, 1, 1)).has_value(),
          "limiter: the smallest values are accepted");
    {
        // The sliding window: 4 calls, 1 kept for cancels.
        auto l = make_limiter(rate_config(4, 1));
        check(l.config() == rate_config(4, 1), "limiter: config kept");
        check(!l.check_send(at(0)) && l.order_calls_in_window(at(0)) == 0u &&
                  !l.order_window_full(at(0)),
              "limiter: an empty window admits a send");
        l.record_order_calls(at(0), 2);
        check(l.order_calls_in_window(at(0)) == 2u && !l.check_send(at(0)),
              "limiter: 2 of 4 with headroom 1 admits a send");
        l.record_order_calls(at(10 * ms), 1);
        check(l.check_send(at(10 * ms)) == o::ThrottleReason::ORDER_RATE &&
                  !l.order_window_full(at(10 * ms)),
              "limiter: 3 of 4 leaves only the headroom: ORDER_RATE, not full");
        l.record_order_calls(at(20 * ms), 1);
        check(l.order_window_full(at(20 * ms)) && l.order_calls_in_window(at(20 * ms)) == 4u,
              "limiter: 4 of 4 is full");
        check(l.order_calls_in_window(at(rate_window - 1)) == 4u,
              "limiter: nothing expires at window - 1 ns");
        check(l.order_calls_in_window(at(rate_window)) == 2u && !l.check_send(at(rate_window)),
              "limiter: calls expire exactly one window later");
        check(l.order_calls_in_window(at(rate_window + 10 * ms - 1)) == 2u &&
                  l.order_calls_in_window(at(rate_window + 10 * ms)) == 1u &&
                  l.order_calls_in_window(at(rate_window + 20 * ms)) == 0u,
              "limiter: the window slides call by call");
        check(l.order_calls() == 4u && l.queries_in_window(at(0)) == 0u && l.cancels_taken() == 0u,
              "limiter: order calls use neither the query window nor the budget");
    }
    {
        // More calls than the limit at once (a kill-switch pass).
        auto l = make_limiter(rate_config(3, 1));
        l.record_order_calls(at(0), 10);
        check(l.order_calls_in_window(at(0)) == 3u && l.order_window_full(at(0)) &&
                  l.order_calls() == 10u,
              "limiter: over the limit: full; the total counts every call");
        check(l.order_window_full(at(rate_window - 1)) &&
                  l.order_calls_in_window(at(rate_window)) == 0u,
              "limiter: full until the window passes");
        l.record_order_calls(at(rate_window), 0);
        check(l.order_calls_in_window(at(rate_window)) == 0u && l.order_calls() == 10u,
              "limiter: zero calls record nothing");
    }
    {
        // The ring keeps the newest calls.
        auto l = make_limiter(rate_config(3, 1));
        for (std::int64_t k = 0; k < 4; ++k) {
            l.record_order_calls(at(k * 10 * ms), 1);
        }
        check(l.order_calls_in_window(at(rate_window)) == 3u &&
                  l.order_calls_in_window(at(rate_window + 10 * ms)) == 2u &&
                  l.order_calls_in_window(at(rate_window + 20 * ms)) == 1u &&
                  l.order_calls_in_window(at(rate_window + 30 * ms)) == 0u,
              "limiter: the ring keeps the newest calls, oldest expiring first");
    }
    {
        // Readings out of order: fail closed.
        auto l = make_limiter(rate_config(3, 1));
        l.record_order_calls(at(50 * ms), 1);
        l.record_order_calls(at(40 * ms), 1);
        check(l.order_calls_in_window(at(40 * ms + rate_window)) == 2u &&
                  l.order_calls_in_window(at(50 * ms + rate_window)) == 0u,
              "limiter: an earlier reading counts from the newest call");
        check(l.order_calls_in_window(at(0)) == 2u,
              "limiter: calls later than the reading still count");
        auto wide = make_limiter(rate_config(3, 1));
        wide.record_order_calls(d::Timestamp{std::numeric_limits<std::int64_t>::min()}, 1);
        check(wide.order_calls_in_window(d::Timestamp{std::numeric_limits<std::int64_t>::max()}) ==
                  1u,
              "limiter: a call whose age overflows still counts");
    }
    {
        // Queries: their own window; a refused query is not recorded.
        auto l = make_limiter(rate_config(3, 1, 2));
        check(l.try_query(at(0)) && l.try_query(at(5 * ms)) && !l.try_query(at(5 * ms)),
              "limiter: queries up to the limit, then refused");
        check(l.queries() == 2u && l.queries_in_window(at(5 * ms)) == 2u,
              "limiter: a refused query is not recorded");
        check(!l.try_query(at(rate_window - 1)) && l.try_query(at(rate_window)) &&
                  l.queries() == 3u,
              "limiter: a query slot frees exactly one window later");
        check(l.order_calls_in_window(at(rate_window)) == 0u && l.order_calls() == 0u,
              "limiter: queries do not use the order window");
    }
    {
        // The cancel budget.
        auto l = make_limiter(rate_config(3, 1, 10, 3));
        l.record_cancels_taken(2);
        check(!l.cancel_budget_exhausted() && !l.check_send(at(0)) &&
                  l.order_calls_in_window(at(0)) == 0u,
              "limiter: 2 of 3 cancels: sends admitted; taken cancels are not calls");
        l.record_cancels_taken(1);
        check(l.cancel_budget_exhausted() && l.cancels_taken() == 3u &&
                  l.check_send(at(0)) == o::ThrottleReason::CANCEL_BUDGET,
              "limiter: the budget used up refuses sends, even with an empty window");
        l.record_order_calls(at(0), 3);
        check(l.check_send(at(0)) == o::ThrottleReason::CANCEL_BUDGET,
              "limiter: the budget is reported before the rate");
        check(l.check_send(at(10 * rate_window)) == o::ThrottleReason::CANCEL_BUDGET,
              "limiter: the budget is never replenished");
    }
    {
        auto l = make_limiter(rate_config(1, 0));
        check(!l.check_send(at(0)), "limiter: headroom 0 admits the only call");
        l.record_order_calls(at(0), 1);
        check(l.check_send(at(0)) == o::ThrottleReason::ORDER_RATE && l.order_window_full(at(0)),
              "limiter: headroom 0: then refused");
    }
}

// Sends refused before the gate; cancels never refused.
void test_rate_limit_sends()
{
    {
        Rig rig{test_config(), std::nullopt, rate_config(3, 1)};
        check(rig.engine().rate_limiter() == &rig.limiter(),
              "rate sends: the engine counts with the limiter");
        const auto first = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        const auto second = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        check(rig.limiter().order_calls_in_window(rig.now()) == 2u,
              "rate sends: each send counted");
        const auto third = rig.approve(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        if (!third) {
            return;
        }
        const std::uint64_t appends = rig.journal().appends();
        const auto refused = rig.engine().send_request(*third);
        check(refused.status == Status::RATE_LIMITED && !refused.gate &&
                  rig.engine().order_count() == 2u && rig.port().submits() == 2u &&
                  rig.journal().appends() == appends,
              "rate sends: RATE_LIMITED before the gate; nothing created, sent, or journaled");
        check(rig.engine().counters().rate_limited_sends == 1u &&
                  rig.engine().counters().requests_not_sent == 0u &&
                  rig.engine().counters().cancel_budget_refusals == 0u &&
                  rig.trading_state() == State::PAPER && rig.engine().triggers().empty() &&
                  !rig.kill().is_active(),
              "rate sends: counted; the engine is not halted");
        (void)rig.poll_at(1 * ms);
        check(!rig.engine().request_cancel(d::OrderId{first}).has_value() &&
                  rig.limiter().order_calls_in_window(rig.now()) == 3u,
              "rate sends: a cancel uses the headroom");
        check(!rig.engine().request_cancel(d::OrderId{second}).has_value() &&
                  rig.limiter().order_window_full(rig.now()) && rig.port().cancels() == 2u &&
                  rig.limiter().cancels_taken() == 2u,
              "rate sends: a cancel is never refused, even over the limit");
        (void)rig.poll_at(rate_window + 1 * ms - 1);
        check(rig.state(first) == S::CANCELLED && rig.state(second) == S::CANCELLED &&
                  rig.engine().send_request(*third).status == Status::RATE_LIMITED,
              "rate sends: limited until the cancels leave the window");
        rig.set_time(rate_window + 1 * ms);
        check(rig.engine().send_request(*third).status == Status::SENT &&
                  rig.engine().counters().rate_limited_sends == 2u && rig.port().submits() == 3u,
              "rate sends: sent once the window has room");
    }
    {
        // A send the port refused is a call; one the gate blocks is not.
        Rig rig{test_config(), std::nullopt, rate_config(3, 1)};
        const auto down = rig.approve(script_of({sig(1 * ms, T::ACK)}));
        const auto blocked = rig.approve(script_of({sig(1 * ms, T::ACK)}));
        if (!down || !blocked) {
            return;
        }
        rig.set_time(1 * ms);
        check(!rig.matcher().disconnect().has_value(), "rate sends: venue down");
        check(rig.engine().send_request(*down).status == Status::NOT_SENT &&
                  rig.limiter().order_calls_in_window(rig.now()) == 1u,
              "rate sends: a send the port refused is counted");
        check(!rig.matcher().reconnect().has_value(), "rate sends: venue back");
        (void)rig.kill().activate_by_operator(operator_id, "block", rig.trading());
        check(rig.engine().send_request(*blocked).status == Status::BLOCKED &&
                  rig.limiter().order_calls() == 1u,
              "rate sends: a send the gate blocked never reached the port: not counted");
    }
    {
        // No limiter: no rate-limit status, as before TPLAT-081.
        Rig rig;
        for (int k = 0; k < 5; ++k) {
            (void)rig.place(script_of({sig(1 * ms, T::ACK)}));
        }
        check(rig.engine().rate_limiter() == nullptr && rig.port().submits() == 5u &&
                  rig.engine().counters().rate_limited_sends == 0u,
              "rate sends: without a limiter nothing is limited");
    }
}

// The session cancel budget refuses new sends, never a cancel.
void test_cancel_budget()
{
    Rig rig{test_config(), std::nullopt, rate_config(10, 1, 10, 2)};
    const auto a1 = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
    const auto a2 = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
    const auto a3 = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
    (void)rig.poll_at(1 * ms);
    rig.set_time(2 * ms);
    check(!rig.matcher().disconnect().has_value(), "budget: venue down");
    check(rig.engine().request_cancel(d::OrderId{a1}) == o::OrderCallError::PORT_REFUSED &&
              rig.limiter().cancels_taken() == 0u && rig.limiter().order_calls() == 4u,
          "budget: a refused cancel is a call, not a cancel taken");
    check(!rig.matcher().reconnect().has_value(), "budget: venue back");
    check(!rig.engine().request_cancel(d::OrderId{a1}).has_value() &&
              !rig.engine().request_cancel(d::OrderId{a2}).has_value() &&
              rig.limiter().cancels_taken() == 2u && rig.limiter().cancel_budget_exhausted(),
          "budget: two cancels taken use it up");
    const auto next = rig.approve(script_of({sig(1 * ms, T::ACK)}));
    if (!next) {
        return;
    }
    const auto refused = rig.engine().send_request(*next);
    check(refused.status == Status::CANCEL_BUDGET_EXHAUSTED && !refused.gate &&
              rig.engine().order_count() == 3u && rig.port().submits() == 3u &&
              rig.engine().counters().cancel_budget_refusals == 1u &&
              rig.engine().counters().rate_limited_sends == 0u,
          "budget: CANCEL_BUDGET_EXHAUSTED before the gate; nothing created or sent");
    check(rig.trading_state() == State::PAPER && rig.engine().triggers().empty() &&
              !rig.kill().is_active(),
          "budget: the engine is not halted");
    check(!rig.engine().request_cancel(d::OrderId{a3}).has_value() &&
              rig.limiter().cancels_taken() == 3u && rig.port().cancels() == 4u,
          "budget: a cancel past the budget is still sent");
    (void)rig.poll_at(10 * rate_window);
    check(rig.state(a3) == S::CANCELLED &&
              rig.engine().send_request(*next).status == Status::CANCEL_BUDGET_EXHAUSTED,
          "budget: time does not replenish it");
}

// A query over the limit waits for a later poll and is not an attempt.
void test_query_limit()
{
    Rig rig{test_config(), std::nullopt, rate_config(3, 1, 1, 100, rate_window, 10 * sec)};
    const auto a = rig.place(script_of({sig(1 * ms, T::SEND_UNKNOWN)}));
    const auto b = rig.place(script_of({sig(1 * ms, T::SEND_UNKNOWN)}));
    (void)rig.poll_at(1 * ms);
    check(rig.state(a) == S::ACKNOWLEDGED && rig.state(b) == S::SUBMITTED_UNKNOWN &&
              rig.queries().calls() == 1u && rig.engine().counters().queries_deferred == 1u,
          "query limit: one query per window; the second waits");
    for (std::int64_t t = 2 * ms; t < 1 * ms + rate_window; t += 10 * ms) {
        (void)rig.poll_at(t);
    }
    (void)rig.poll_at(1 * ms + rate_window - 1);
    check(rig.state(b) == S::SUBMITTED_UNKNOWN && rig.queries().calls() == 1u &&
              rig.engine().counters().queries == 1u &&
              rig.engine().counters().query_answers_unusable == 0u &&
              rig.engine().counters().queries_deferred > max_attempts,
          "query limit: deferred queries are not attempts, however many polls");
    (void)rig.poll_at(1 * ms + rate_window);
    check(rig.state(b) == S::ACKNOWLEDGED && rig.queries().calls() == 2u &&
              rig.limiter().queries() == 2u,
          "query limit: asked once the window has room");
}

// The automatic kill-switch cancel pass (the ADR-0004 Q03 finding).
void test_kill_switch_auto_resend()
{
    {
        Rig rig{test_config(), std::nullopt, rate_config(10, 1)};
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.matcher().disconnect().has_value(), "auto resend: venue down");
        const ks::ActivationReport report =
            rig.kill().activate_by_operator(operator_id, "auto resend", rig.trading());
        rig.engine().apply_cancel_summary(report.cancels);
        check(report.cancels.failures.size() == 1u && rig.limiter().order_calls() == 2u &&
                  rig.limiter().cancels_taken() == 0u,
              "auto resend: the failed cancel is a call, not a cancel taken");
        (void)rig.poll_at(2 * ms + retry_backoff - 1);
        check(rig.engine().counters().cancel_retries == 0u && rig.port().cancels() == 1u,
              "auto resend: no pass before the backoff");
        (void)rig.poll_at(2 * ms + retry_backoff);
        check(rig.engine().counters().cancel_retries == 1u && rig.port().cancels() == 2u &&
                  rig.state(id) == S::ACKNOWLEDGED,
              "auto resend: a pass at the backoff; it fails while the venue is down");
        (void)rig.poll_at(2 * ms + 2 * retry_backoff - 1);
        check(rig.port().cancels() == 2u,
              "auto resend: the next pass waits a backoff after the previous one");
        check(!rig.matcher().reconnect().has_value(), "auto resend: venue back");
        (void)rig.poll_at(2 * ms + 2 * retry_backoff);
        check(rig.engine().counters().cancel_retries == 2u && rig.state(id) == S::CANCEL_PENDING &&
                  rig.limiter().cancels_taken() == 1u,
              "auto resend: the pass after the reconnect is taken: CANCEL_PENDING");
        (void)rig.poll_at(2 * ms + 2 * retry_backoff + 1 * ms);
        check(rig.state(id) == S::CANCELLED && rig.kill().working_order_count() == 0u,
              "auto resend: CANCELLED and deregistered");
        (void)rig.poll_at(2 * ms + 10 * retry_backoff);
        check(rig.engine().counters().cancel_retries == 2u && rig.port().cancels() == 3u,
              "auto resend: nothing left to send: no pass");
        check(rig.trading_state() == State::HALTED && rig.kill().is_active(),
              "auto resend: the latch and the halt stay for the operator");
    }
    {
        // A manual pass restarts the backoff.
        Rig rig{test_config(), std::nullopt, rate_config(10, 1)};
        (void)rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.matcher().disconnect().has_value(), "auto resend, manual: venue down");
        const ks::ActivationReport report =
            rig.kill().activate_by_operator(operator_id, "manual", rig.trading());
        rig.engine().apply_cancel_summary(report.cancels);
        rig.set_time(5 * ms);
        const auto manual = rig.engine().request_kill_switch_cancels();
        check(manual && manual->failures.size() == 1u && rig.port().cancels() == 2u,
              "auto resend, manual: the manual pass fails while down");
        (void)rig.poll_at(5 * ms + retry_backoff - 1);
        check(rig.engine().counters().cancel_retries == 0u && rig.port().cancels() == 2u,
              "auto resend, manual: no automatic pass within a backoff of it");
        (void)rig.poll_at(5 * ms + retry_backoff);
        check(rig.engine().counters().cancel_retries == 1u && rig.port().cancels() == 3u,
              "auto resend, manual: then the automatic pass");
    }
    {
        // Deferred while the order window is full.
        Rig rig{test_config(), std::nullopt, rate_config(3, 1)};
        const auto a = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        const auto b = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.matcher().disconnect().has_value(), "auto resend, full: venue down");
        const ks::ActivationReport report =
            rig.kill().activate_by_operator(operator_id, "full", rig.trading());
        rig.engine().apply_cancel_summary(report.cancels);
        check(report.cancels.failures.size() == 2u && rig.limiter().order_window_full(rig.now()),
              "auto resend, full: the failed cancels fill the order window");
        rig.set_time(50 * ms);
        check(!rig.matcher().reconnect().has_value(), "auto resend, full: venue back");
        (void)rig.poll_at(rate_window - 1);
        check(rig.engine().counters().cancel_retries == 0u &&
                  rig.engine().counters().cancel_retries_deferred == 1u &&
                  rig.port().cancels() == 2u,
              "auto resend, full: a due pass is deferred");
        (void)rig.poll_at(rate_window);
        check(rig.engine().counters().cancel_retries == 1u && rig.state(a) == S::CANCEL_PENDING &&
                  rig.state(b) == S::CANCEL_PENDING,
              "auto resend, full: sent once the window has room");
    }
    {
        // No pass while the latch is clear.
        Rig rig{test_config(), std::nullopt, rate_config(10, 1)};
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        (void)rig.poll_at(1 * ms);
        (void)rig.poll_at(10 * retry_backoff);
        check(rig.state(id) == S::ACKNOWLEDGED && rig.engine().counters().cancel_retries == 0u &&
                  rig.port().cancels() == 0u,
              "auto resend: nothing while the latch is clear");
    }
    {
        // Without a limiter only a manual pass resends (as before TPLAT-081).
        Rig rig;
        const auto id = rig.place(script_of({sig(1 * ms, T::ACK)}, confirm_cancel()));
        (void)rig.poll_at(1 * ms);
        rig.set_time(2 * ms);
        check(!rig.matcher().disconnect().has_value(), "auto resend, none: venue down");
        const ks::ActivationReport report =
            rig.kill().activate_by_operator(operator_id, "none", rig.trading());
        rig.engine().apply_cancel_summary(report.cancels);
        rig.set_time(3 * ms);
        check(!rig.matcher().reconnect().has_value(), "auto resend, none: venue back");
        (void)rig.poll_at(10 * retry_backoff);
        check(rig.state(id) == S::ACKNOWLEDGED && rig.port().cancels() == 1u &&
                  rig.engine().counters().cancel_retries == 0u,
              "auto resend, none: no automatic pass without a limiter");
    }
}

// Fills across a disconnect: the order is unresolved; a fill delivered after
// the reconnect is journaled and remembered but not applied, and a
// redelivery is suppressed. Reconciliation settles the order at the venue's
// cumulative quantity (nothing under-counted); later redeliveries are
// suppressed (nothing double-counted), and an identifier reused with other
// terms is still a CONFLICT that fails closed (ADR-0003 Addendum 2).
void test_fills_across_disconnect()
{
    Rig rig;
    const auto id = rig.place(script_of(
        {sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4), fill(10 * ms, T::PARTIAL_FILL, 3)},
        confirm_cancel()));
    (void)rig.poll_at(2 * ms);
    check(rig.state(id) == S::PARTIALLY_FILLED && rig.filled(id) == 4,
          "disconnect fills: 4 applied before the disconnect");
    rig.set_time(4 * ms);
    check(!rig.matcher().disconnect().has_value(), "disconnect fills: venue down");
    rig.engine().on_disconnect();
    check(rig.state(id) == S::RECONCILIATION_REQUIRED && rig.trading_state() == State::HALTED,
          "disconnect fills: unresolved, halted");
    rig.set_time(8 * ms);
    check(!rig.matcher().reconnect().has_value(), "disconnect fills: venue back");
    for (const d::OrderEvent& e : distinct_fills(rig)) {
        rig.port().deliver(e);
    }
    (void)rig.poll_at(10 * ms);
    check(rig.state(id) == S::RECONCILIATION_REQUIRED && rig.filled(id) == 4 &&
              rig.engine().deduplicator().seen_count(d::OrderId{id}) == 2u &&
              rig.engine().counters().duplicates_suppressed == 1u &&
              rig.engine().counters().fail_closed_triggers == 1u,
          "disconnect fills: the new fill is remembered, not applied; the redelivery suppressed");

    rig.set_time(12 * ms);
    check(!rig.reset_latch().has_value(), "disconnect fills: latch reset");
    (void)rig.recover();
    check(rig.resolve() == 1u && rig.state(id) == S::PARTIALLY_FILLED && rig.filled(id) == 7,
          "disconnect fills: settled at the venue's 7, nothing under-counted");
    if (rig.trading_state() != State::RECONCILING) {
        (void)rig.recover();
    }
    check(is_match(rig.reconcile()), "disconnect fills: MATCH");
    (void)rig.enable();
    check(rig.trading_state() == State::PAPER, "disconnect fills: enabled again");

    const std::vector<d::OrderEvent> fills = distinct_fills(rig);
    check(fills.size() == 2u, "disconnect fills: two distinct fills delivered");
    for (const d::OrderEvent& e : fills) {
        rig.port().deliver(e);
    }
    (void)rig.poll_at(14 * ms);
    check(rig.state(id) == S::PARTIALLY_FILLED && rig.filled(id) == 7 &&
              rig.engine().counters().duplicates_suppressed == 3u &&
              rig.trading_state() == State::PAPER,
          "disconnect fills: later redeliveries suppressed, nothing double-counted");

    if (fills.size() == 2u) {
        const d::OrderEvent& second = fills[1];
        rig.port().deliver(d::OrderEvent::create(second.header(), second.client_order_id(),
                                                 second.external_order_id(), second.type(),
                                                 d::Quantity{2}, second.fill_price(),
                                                 second.event_time(), second.venue_fill_id())
                               .value());
    }
    (void)rig.poll_at(16 * ms);
    check(rig.state(id) == S::RECONCILIATION_REQUIRED && rig.filled(id) == 7 &&
              rig.engine().counters().fill_id_conflicts == 1u &&
              rig.trading_state() == State::HALTED &&
              rig.engine().triggers().back() == Cause::INVALID_ORDER_TRANSITION,
          "disconnect fills: a reused identifier with other terms is a CONFLICT, fail closed");
    check_rebuilds(rig, "disconnect fills");
}

// ---------------------------------------------------------------------------
// Source scans: no I/O, ambient time, threads, randomness, or assert; only
// the allowed includes; no request creation and no direct send
// ---------------------------------------------------------------------------

constexpr std::string_view banned_tokens[] = {
    // Ambient time.
    "system_clock",
    "steady_clock",
    "high_resolution_clock",
    "utc_clock",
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
    "<ws2",
    "<sys/socket.h>",
    "<netinet",
    "WSAStartup",
    "socket(",
    "getaddrinfo",
    "fopen",
    "CreateFile",
    "getenv",
    "printf",
    "std::cout",
    // Threads.
    "<thread>",
    "std::thread",
    "std::jthread",
    "<mutex>",
    "<atomic>",
    "<future>",
    "std::async",
    "CreateThread",
    "_beginthread",
    "<condition_variable>",
    // Randomness.
    "<random>",
    "rand(",
    "random_device",
    "mt19937",
    // Debug-only checks (runtime checks are required).
    "<cassert>",
    "assert(",
    // No request creation, no direct send, no other component.
    "ExecutionRequestIssuer",
    "ExecutionIssuanceKey",
    "::issue(",
    ".submit(",
    "->submit(",
    " rms::",
    "(rms::",
    "trading_platform::rms",
    "trading_platform/rms/",
    "trading_platform/adapters/",
    "reconciliation::",
    "trading_platform/reconciliation/",
    "trading_platform/replay/",
    "trading_platform/observability/",
    "OperatorConsole",
    "OperatorAuthority::grant",
};

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::vector<std::string> banned_in(const std::string& text)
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

void test_source_scan(const std::filesystem::path& root)
{
    std::vector<std::filesystem::path> files;
    for (const auto& dir : {root / "include" / "trading_platform" / "orchestration",
                            root / "src" / "orchestration"}) {
        for (const auto& f : sources_under(dir)) {
            files.push_back(f);
        }
    }
    check(files.size() == 2u, "scan: orchestration header and source");
    // The TPLAT-079 circuit breaker lives in these two files, so every scan
    // below (ambient time, I/O, threads, randomness, includes, noexcept)
    // covers it.
    check(read_text(root / "include" / "trading_platform" / "orchestration" / "orchestration.hpp")
                      .find("class ExecutionCircuitBreaker {") != std::string::npos &&
              read_text(root / "src" / "orchestration" / "orchestration.cpp")
                      .find("ExecutionCircuitBreaker::reset(") != std::string::npos,
          "scan: the circuit breaker is in the scanned orchestration files");
    check(read_text(root / "include" / "trading_platform" / "orchestration" / "orchestration.hpp")
                      .find("class VenueRateLimiter {") != std::string::npos &&
              read_text(root / "src" / "orchestration" / "orchestration.cpp")
                      .find("VenueRateLimiter::try_query(") != std::string::npos,
          "scan: the rate limiter is in the scanned orchestration files");
    for (const auto& file : files) {
        const std::string text = read_text(file);
        for (const std::string& token : banned_in(text)) {
            check(false, "scan: banned token '" + token + "' in " + file.string());
        }
        // The word "submit" never appears: the only send is the gate's.
        check(text.find("submit") == std::string::npos, "scan: no 'submit' in " + file.string());
        std::istringstream lines{text};
        std::string line;
        while (std::getline(lines, line)) {
            if (line.rfind("#include <trading_platform/", 0) == 0) {
                const bool allowed =
                    line.rfind("#include <trading_platform/domain/", 0) == 0 ||
                    line == "#include <trading_platform/audit/journal.hpp>" ||
                    line == "#include <trading_platform/audit/sha256.hpp>" ||
                    line == "#include <trading_platform/execution/execution_port.hpp>" ||
                    line == "#include <trading_platform/kill_switch/kill_switch.hpp>" ||
                    line == "#include <trading_platform/orchestration/orchestration.hpp>";
                check(allowed, "scan: allowed include in " + file.string() + ": " + line);
            } else if (line.rfind("#include \"", 0) == 0) {
                check(false, "scan: no quoted include in " + file.string() + ": " + line);
            }
        }
    }
    // Every function declared in the header is noexcept: each declaration
    // statement (ending in `;`, with a parameter list), comments removed.
    {
        const std::string header = read_text(root / "include" / "trading_platform" /
                                             "orchestration" / "orchestration.hpp");
        std::size_t declarations = 0;
        std::string statement;
        std::istringstream lines{header};
        std::string line;
        while (std::getline(lines, line)) {
            const auto slash = line.find("//");
            if (slash != std::string::npos) {
                line.erase(slash);
            }
            for (const char ch : line) {
                statement.push_back(ch);
                if (ch != ';' && ch != '{' && ch != '}') {
                    continue;
                }
                const bool is_function = ch == ';' && statement.find('(') != std::string::npos &&
                                         statement.find("= delete") == std::string::npos &&
                                         statement.find("= default") == std::string::npos &&
                                         statement.find("return") == std::string::npos &&
                                         statement.find("inline constexpr") == std::string::npos &&
                                         statement.find("friend") == std::string::npos;
                if (is_function) {
                    ++declarations;
                    check(statement.find("noexcept") != std::string::npos,
                          "scan: noexcept declaration: " + statement);
                }
                statement.clear();
            }
            statement.push_back(' ');
        }
        check(declarations >= 25u,
              "scan: noexcept scan saw the declarations (" + std::to_string(declarations) + ")");
    }
    // Nothing else in production includes the orchestration header, except
    // the two files of the test-only xts_sandbox target (TPLAT-054), which
    // implement OrderQueryPort; they must include it. The TPLAT-064
    // composition root (include/.../runner and src/platform_runner), which
    // wires the engine, is exempt too (Gate 0 ruling C3); its own test scans
    // it.
    const std::filesystem::path sandbox_files[] = {
        root / "include" / "trading_platform" / "sandbox" / "synthetic_xts_v2.hpp",
        root / "src" / "xts_sandbox" / "synthetic_xts_v2.cpp"};
    std::size_t scanned = 0;
    std::size_t sandbox_includes = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        for (const auto& file : sources_under(dir)) {
            const auto parent = file.parent_path().filename();
            if (parent == "orchestration" || parent == "runner" || parent == "platform_runner") {
                continue;
            }
            const bool includes =
                read_text(file).find("trading_platform/orchestration/") != std::string::npos;
            std::error_code eq;
            const bool is_sandbox = std::filesystem::equivalent(file, sandbox_files[0], eq) ||
                                    std::filesystem::equivalent(file, sandbox_files[1], eq);
            if (is_sandbox) {
                sandbox_includes += includes ? 1u : 0u;
                continue;
            }
            ++scanned;
            check(!includes, "scan: no orchestration include in " + file.string());
        }
    }
    check(sandbox_includes == 2u,
          "scan: only the xts_sandbox header and source include orchestration (got " +
              std::to_string(sandbox_includes) + ")");
    check(scanned > 30u, "scan: production sources scanned for orchestration includes (" +
                             std::to_string(scanned) + ")");
    // Positive controls.
    check(!banned_in(read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp")).empty(),
          "scan: detects file I/O (positive control)");
    check(!banned_in(read_text(root / "src" / "kill_switch" / "kill_switch.cpp")).empty(),
          "scan: detects the gate's submit call (positive control)");
    check(!banned_in("#include <trading_platform/rms/risk_engine.hpp>\n").empty(),
          "scan: detects an rms include (positive control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: orchestration_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_fill_id_contract();
    test_order_event_codec();
    test_order_transition_codec();
    test_duplicate_codec();
    test_config_checks();
    test_deduplicator();
    test_send_and_fills();
    test_duplicate_fills();
    test_fill_without_id();
    test_fill_capacity();
    test_fill_id_conflict();
    test_send_timeout();
    test_request_lost_not_found();
    test_query_unavailable();
    test_stale_answers();
    test_query_answer_matrix();
    test_cancels();
    test_expiry_and_blocks();
    test_trip_with_in_flight();
    test_unknown_and_malformed();
    test_connection_events();
    test_engine_halt_routing();
    test_clock_regression();
    test_journal_failure_at_every_write();
    test_rebuild_and_restore();
    test_unknown_state_policy();
    test_determinism();
    test_breaker_unit();
    test_breaker_clock();
    test_breaker_fault_classes();
    test_breaker_engine_trip();
    test_breaker_engine_calls();
    test_breaker_engine_queries();
    test_breaker_connection_events();
    test_breaker_absent();
    test_breaker_determinism();
    test_cancel_reject_found_working();
    test_cancel_reject_then_fill();
    test_cancel_reject_unusable_answers();
    test_cancel_reject_quantity();
    test_kill_switch_cancel_resend();
    test_fills_across_disconnect();
    test_limiter_unit();
    test_rate_limit_sends();
    test_cancel_budget();
    test_query_limit();
    test_kill_switch_auto_resend();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("orchestration_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
