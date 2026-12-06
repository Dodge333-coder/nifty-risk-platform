// Unit and scenario tests for the reconciliation engine and the simulated
// venue's timeout and disconnect scripting (TPLAT-033): MATCH with the human
// enable; each DiscrepancyKind driving HALTED; unavailable and invalid views;
// the trading-input table; order resolution through RECONCILIATION_RESOLVED
// and the query events; INV-15 end to end with the real RiskEngine (timeout
// => zero further sends until reconciliation and the human enable);
// disconnect recovery; determinism and the canonical encoding; and source
// scans. Self-contained and offline; no external test framework.
//
// Usage: reconciliation_test <repository root>
// The repository root is used only to scan the reconciliation sources. All
// orders, scripts, configs, and views are synthetic and built in memory; the
// test writes no files. Checks are runtime code and are unaffected by NDEBUG
// (ADR-0002 decision 7).

#include <trading_platform/adapters/simulated_matcher.hpp>
#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/memory_journal.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/order_state_machine.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/execution/execution_port.hpp>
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
#include <limits>
#include <map>
#include <optional>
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
namespace r = trading_platform::rms;
namespace rc = trading_platform::reconciliation;

namespace {

using E = ex::ExecutionError;
using RE = rc::ReconciliationError;
using K = d::DiscrepancyKind;
using S = d::OrderState;
using State = d::ReachableTradingState;
using T = d::OrderEventType;
using TE = d::OrderTransitionEvent;
using TrE = d::TradingEvent;
using Code = d::RejectionCode;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Reported numeric values never move.
static_assert(static_cast<int>(RE::EXTERNAL_UNAVAILABLE) == 0);
static_assert(static_cast<int>(RE::VIEW_INVALID) == 1);
static_assert(static_cast<int>(RE::CLOCK_REGRESSION) == 4);
static_assert(static_cast<int>(RE::RESOURCE_EXHAUSTED) == 7);
static_assert(rc::reconciliation_error_count == 8);
static_assert(rc::reconciliation_result_encoding_version == 1);
static_assert(static_cast<int>(E::VENUE_UNREACHABLE) == 16);
static_assert(ex::execution_error_count == 17);
static_assert(ex::to_string(E::VENUE_UNREACHABLE) == "VENUE_UNREACHABLE");
static_assert(static_cast<int>(ad::SubmitFate::DELIVERED) == 0);
static_assert(static_cast<int>(ad::SubmitFate::RESPONSES_LOST) == 1);
static_assert(static_cast<int>(ad::SubmitFate::REQUEST_LOST) == 2);

constexpr bool reconciliation_errors_named()
{
    for (int v = 0; v < rc::reconciliation_error_count; ++v) {
        if (rc::to_string(static_cast<RE>(v)) == "INVALID") {
            return false;
        }
    }
    return rc::to_string(static_cast<RE>(rc::reconciliation_error_count)) == "INVALID";
}
static_assert(reconciliation_errors_named());

// Failures are values; no construction without the factory.
static_assert(noexcept(std::declval<rc::ReconciliationEngine&>().reconcile(
    std::declval<const rc::StateView&>(), std::declval<const std::optional<rc::StateView>&>())));
static_assert(noexcept(rc::trading_input_for(std::declval<const rc::ReconciliationOutcome&>(),
                                             State::PAPER, d::Timestamp{0})));
static_assert(noexcept(rc::resolution_input(std::declval<const rc::OrderRecord&>(),
                                            std::declval<const rc::OrderRecord&>(),
                                            d::Timestamp{0})));
static_assert(noexcept(rc::unresolved_order_count(std::span<const rc::OrderRecord>{})));
static_assert(!std::is_default_constructible_v<rc::ReconciliationEngine>);
static_assert(noexcept(std::declval<ad::SimulatedMatcher&>().disconnect()));
static_assert(noexcept(std::declval<ad::SimulatedMatcher&>().reconnect()));
static_assert(noexcept(std::declval<ad::SimulatedMatcher&>().query_venue()));
static_assert(rc::is_unresolved(S::SUBMITTED_UNKNOWN) &&
              rc::is_unresolved(S::RECONCILIATION_REQUIRED));
static_assert(!rc::is_unresolved(S::SUBMISSION_PENDING) && !rc::is_unresolved(S::CANCEL_PENDING));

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

std::string describe(const std::optional<E>& error)
{
    return error ? std::string{ex::to_string(*error)} : std::string{"accepted"};
}

void expect_error(const std::optional<E>& got, E want, std::string_view what)
{
    check(got == want, std::string{what} + ": expected " + std::string{ex::to_string(want)} +
                           ", got " + describe(got));
}

void expect_accepted(const std::optional<E>& got, std::string_view what)
{
    check(!got.has_value(), std::string{what} + ": expected accepted, got " + describe(got));
}

std::string describe(const rc::ReconciliationOutcome& o)
{
    if (!o.has_value()) {
        return std::string{rc::to_string(o.error())};
    }
    return o.result().status() == d::ReconciliationStatus::MATCH
               ? std::string{"MATCH"}
               : "MISMATCH(" + std::to_string(o.result().discrepancy_count()) + ")";
}

void expect_outcome_error(const rc::ReconciliationOutcome& o, RE want, std::string_view what)
{
    check(!o.has_value() && o.error() == want, std::string{what} + ": expected " +
                                                   std::string{rc::to_string(want)} + ", got " +
                                                   describe(o));
}

bool is_match(const rc::ReconciliationOutcome& o)
{
    return o.has_value() && o.result().status() == d::ReconciliationStatus::MATCH;
}

// ---------------------------------------------------------------------------
// Fixtures (synthetic data only; no real limits, accounts, or venues)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_time = 1'700'000'000'000'000'000;
constexpr std::int64_t sec = 1'000'000'000;
constexpr std::int64_t ms = 1'000'000;
constexpr std::int64_t price_units = 1'000'000;  // 100.0000

constexpr d::ProducerId platform_source{501};
constexpr d::ProducerId venue_source{502};
constexpr d::OperatorId operator_id{31};
constexpr d::InstrumentId inst_a{101};
constexpr d::InstrumentId inst_b{102};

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
    c.version = d::ConfigVersion::create("RISK-RECON-1");
    c.schema_version = r::risk_config_schema_version;
    c.mode = State::PAPER;
    c.effective_from = d::Timestamp{base_time - 3'600 * sec};
    c.change_record_id = r::ChangeRecordId::create("CR-RECON-1");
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

// The order state machine input for a venue event (orchestration mapping, as
// in sim_matcher_test).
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

// Trading state machines brought to a given state through the table.
d::TradingStateMachine reconciling_machine()
{
    auto m = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0));
    (void)m.apply(d::TradingInput::signal(TrE::CONFIG_LOADED, at(0)));
    (void)m.apply(d::TradingInput::signal(TrE::SELF_TESTS_PASSED, at(0)));
    (void)m.apply(d::TradingInput::signal(TrE::WARMUP_COMPLETE, at(0)));
    check(m.reachable_state() == State::RECONCILING, "fixture machine reaches RECONCILING");
    return m;
}

d::TradingStateMachine operating_machine(d::GlobalTradingState mode)
{
    auto m = reconciling_machine();
    (void)m.apply(d::TradingInput::signal(TrE::RECONCILIATION_MATCH, at(0)));
    (void)m.apply(d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id, mode, at(0)));
    check(m.state() == mode, "fixture machine reaches the operating mode");
    return m;
}

// Counts every call through the port (INV-15: sends are counted here).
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

// ---------------------------------------------------------------------------
// View builders
// ---------------------------------------------------------------------------

rc::OrderRecord rec(std::uint64_t id, S state, std::int64_t ordered, std::int64_t filled,
                    d::Side side = d::Side::BUY, d::InstrumentId instrument = inst_a)
{
    return rc::OrderRecord{d::OrderId{id},       instrument, side,
                           d::Quantity{ordered}, state,      d::Quantity{filled}};
}

d::PositionSnapshot pos(d::InstrumentId instrument, std::int64_t net, d::PositionSource source,
                        d::Timestamp as_of)
{
    return d::PositionSnapshot::create(header(3, as_of), instrument, source, d::Quantity{net}, 0u,
                                       no_money(), no_money(), as_of)
        .value();
}

rc::StateView internal_view(std::vector<rc::OrderRecord> orders,
                            std::vector<std::pair<d::InstrumentId, std::int64_t>> positions = {},
                            d::Timestamp as_of = at(0))
{
    rc::StateView v{platform_source, as_of, std::move(orders), {}};
    for (const auto& [instrument, net] : positions) {
        v.positions.push_back(pos(instrument, net, d::PositionSource::INTERNAL, as_of));
    }
    return v;
}

rc::StateView external_view(std::vector<rc::OrderRecord> orders,
                            std::vector<std::pair<d::InstrumentId, std::int64_t>> positions = {},
                            d::Timestamp as_of = at(0))
{
    rc::StateView v{venue_source, as_of, std::move(orders), {}};
    for (const auto& [instrument, net] : positions) {
        v.positions.push_back(pos(instrument, net, d::PositionSource::EXTERNAL, as_of));
    }
    return v;
}

d::Discrepancy disc(d::InstrumentId instrument, K kind, std::int64_t internal_qty,
                    std::int64_t external_qty)
{
    return d::Discrepancy{instrument, kind, d::Quantity{internal_qty}, d::Quantity{external_qty}};
}

// A standalone engine on its own clock.
struct EngineEnv {
    d::ManualClock clock{at(0)};
    std::optional<rc::ReconciliationEngine> engine =
        rc::ReconciliationEngine::create(clock, recon_identity, recon_policy);

    rc::ReconciliationOutcome run(const rc::StateView& internal,
                                  const std::optional<rc::StateView>& external)
    {
        return engine->reconcile(internal, external);
    }
};

// ---------------------------------------------------------------------------
// Harness: RMS, simulated matcher, order and trading state machines, and the
// reconciliation engine, wired as orchestration would wire them
// ---------------------------------------------------------------------------

class Harness {
  public:
    explicit Harness(bool to_paper = true)
        : clock_{at(0)},
          rms_{journal_, clock_, risk_config(), record_of(risk_config()), rms_identity},
          matcher_{ad::SimulatedMatcher::create(clock_, sim_identity)},
          recon_{rc::ReconciliationEngine::create(clock_, recon_identity, recon_policy)},
          trading_{d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0))}
    {
        check(!rms_.config_error().has_value(), "harness: RMS config accepted");
        check(matcher_.has_value(), "harness: matcher created");
        check(recon_.has_value(), "harness: reconciliation engine created");
        port_.wrap(*matcher_);
        if (to_paper) {
            bring_up();
        }
    }
    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    d::ManualClock& clock() { return clock_; }
    ad::SimulatedMatcher& matcher() { return *matcher_; }
    CountingPort& port() { return port_; }
    const d::TradingStateMachine& trading() const { return trading_; }
    const d::OrderStateMachine& machine(std::uint64_t id) const { return machines_.at(id); }
    const std::vector<d::OrderEvent>& delivered() const { return delivered_; }
    const std::optional<E>& last_query_error() const { return last_query_error_; }

    void set_time(std::int64_t offset) { clock_.set_time(at(offset)); }

    d::TradingTransition apply_trading(const d::TradingInput& input)
    {
        return trading_.apply(input);
    }

    // BOOT through RECONCILING, MATCH on empty views, and the human enable.
    void bring_up()
    {
        const d::Timestamp now = clock_.peek();
        (void)apply_trading(d::TradingInput::signal(TrE::CONFIG_LOADED, now));
        (void)apply_trading(d::TradingInput::signal(TrE::SELF_TESTS_PASSED, now));
        (void)apply_trading(d::TradingInput::signal(TrE::WARMUP_COMPLETE, now));
        check(trading_.reachable_state() == State::RECONCILING, "bring-up: RECONCILING");
        const auto outcome = reconcile();
        check(is_match(outcome), "bring-up: empty views MATCH, got " + describe(outcome));
        check(trading_.reachable_state() == State::RECONCILING && trading_.reconciliation_matched(),
              "bring-up: MATCH recorded, still RECONCILING");
        const auto enabled = enable(d::GlobalTradingState::PAPER);
        check(enabled.outcome == d::TradingTransitionOutcome::APPLIED &&
                  trading_.reachable_state() == State::PAPER,
              "bring-up: human enable to PAPER");
    }

    d::TradingTransition enable(d::GlobalTradingState mode)
    {
        return apply_trading(
            d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id, mode, clock_.peek()));
    }

    d::TradingTransition recover()
    {
        return apply_trading(d::TradingInput::recovery(operator_id, true, clock_.peek()));
    }

    // One RMS evaluation with inputs derived from the internal state.
    r::RiskEvaluationResult evaluate(std::uint64_t intent, d::Side side, std::int64_t quantity,
                                     d::InstrumentId instrument = inst_a)
    {
        const d::Timestamp now = clock_.peek();
        const auto terms =
            d::OrderTerms::create(instrument, d::StrategyId{5}, side, d::Quantity{quantity},
                                  d::OrderType::LIMIT, px(price_units), d::TimeInForce::DAY)
                .value();
        const auto order_intent =
            d::OrderIntent::create(header(intent * 10 + 1, now), d::IntentId{intent}, terms)
                .value();
        const auto market =
            d::MarketState::create(header(intent * 10 + 2, now), instrument, px(price_units), now,
                                   d::Duration{0}, d::MarketValidity{true, true, true})
                .value();
        const auto position =
            d::PositionSnapshot::create(header(intent * 10 + 3, now), instrument,
                                        d::PositionSource::INTERNAL, net_position(instrument), 0u,
                                        no_money(), no_money(), now)
                .value();
        std::int64_t working_buy = 0;
        std::int64_t working_sell = 0;
        std::uint32_t open = 0;
        std::vector<d::OrderId> live;
        for (const auto& [id, m] : machines_) {
            if (d::is_terminal(m.state())) {
                continue;
            }
            ++open;
            live.push_back(d::OrderId{id});
            if (m.terms().instrument() == instrument) {
                (m.terms().side() == d::Side::BUY ? working_buy : working_sell) +=
                    m.remaining_quantity().value();
            }
        }
        const rc::StateView view = internal();
        const r::RiskInputs inputs{
            .intent = order_intent,
            .market = market,
            .position = position,
            .working_buy_quantity = d::Quantity{working_buy},
            .working_sell_quantity = d::Quantity{working_sell},
            .open_order_count = open,
            .unresolved_order_count = rc::unresolved_order_count(view.orders),
            .live_client_order_ids = std::span<const d::OrderId>{live},
            .gross_exposure = no_money(),
            .net_exposure = no_money(),
            .daily_loss = no_money(),
            .drawdown = no_money(),
            .margin = r::MarginView{*d::Money::parse("1000000"), *d::Money::parse("1000")},
            .kill_switch_active = false,
            .kill_switch_epoch = d::KillSwitchEpoch{1},
            .execution_health = r::ExecutionHealth::HEALTHY,
            .time_health = d::TimeHealth::RELIABLE,
        };
        return rms_.evaluate_order(inputs, trading_.reachable_state());
    }

    // RMS evaluation; if approved, the order state machine, the script, and
    // the send through the counting port. Returns the client order ID sent.
    std::optional<std::uint64_t> order(std::uint64_t intent, d::Side side, std::int64_t quantity,
                                       ad::OrderScript script, d::InstrumentId instrument = inst_a)
    {
        last_result_ = evaluate(intent, side, quantity, instrument);
        if (last_result_->status != r::EvaluationStatus::APPROVED || !last_result_->request) {
            return std::nullopt;
        }
        const d::ExecutionRequest& request = *last_result_->request;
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
            apply(id, d::OrderInput::signal(TE::SEND_ACCEPTED, clock_.peek()));
        }
        return id;
    }

    const std::optional<r::RiskEvaluationResult>& last_result() const { return last_result_; }

    // Steps the matcher through the port and applies every returned event.
    std::optional<E> step()
    {
        const ex::EventBatch batch = port_.advance_to(clock_.peek());
        if (!batch.has_value()) {
            return batch.error();
        }
        for (const d::OrderEvent& e : batch.events()) {
            delivered_.push_back(e);
            // Orders sent outside order() have no state machine here.
            if (machines_.contains(e.client_order_id().value())) {
                (void)apply(e.client_order_id().value(), to_input(e));
            }
        }
        return std::nullopt;
    }

    // CANCEL_APPROVED, the cancel through the port, then CANCEL_SENT.
    std::optional<E> cancel(std::uint64_t id)
    {
        (void)apply(id, d::OrderInput::signal(TE::CANCEL_APPROVED, clock_.peek()));
        const auto error = port_.request_cancel(d::OrderId{id});
        if (!error) {
            (void)apply(id, d::OrderInput::signal(TE::CANCEL_SENT, clock_.peek()));
        }
        return error;
    }

    d::OrderTransition apply(std::uint64_t id, const d::OrderInput& input)
    {
        return machines_.at(id).apply(input);
    }

    // Orchestration's send timeout: the outcome of the send is unknown.
    void send_timeout(std::uint64_t id)
    {
        const auto t = apply(id, d::OrderInput::signal(TE::SEND_OUTCOME_UNKNOWN, clock_.peek()));
        check(t.to == S::SUBMITTED_UNKNOWN, "send timeout: SUBMITTED_UNKNOWN");
    }

    // The venue connection drops: every non-terminal order to
    // RECONCILIATION_REQUIRED, and the trading state fails closed.
    void drop_connection()
    {
        expect_accepted(matcher_->disconnect(), "disconnect");
        for (auto& [id, m] : machines_) {
            if (!d::is_terminal(m.state())) {
                (void)m.apply(d::OrderInput::signal(TE::DISCONNECT, clock_.peek()));
            }
        }
        if (trading_.reachable_state() == State::PAPER ||
            trading_.reachable_state() == State::SHADOW) {
            (void)apply_trading(
                d::TradingInput::trigger(d::FailClosedCause::EXECUTION_DISCONNECT, clock_.peek()));
        }
    }

    d::Quantity net_position(d::InstrumentId instrument) const
    {
        std::int64_t net = 0;
        for (const auto& [id, m] : machines_) {
            if (m.terms().instrument() == instrument) {
                net += m.terms().side() == d::Side::BUY ? m.cumulative_filled().value()
                                                        : -m.cumulative_filled().value();
            }
        }
        return d::Quantity{net};
    }

    rc::StateView internal() const
    {
        rc::StateView v{platform_source, clock_.peek(), {}, {}};
        std::map<std::uint64_t, bool> instruments;
        for (const auto& [id, m] : machines_) {
            v.orders.push_back(rc::OrderRecord{d::OrderId{id}, m.terms().instrument(),
                                               m.terms().side(), m.ordered_quantity(), m.state(),
                                               m.cumulative_filled()});
            instruments[m.terms().instrument().value()] = true;
        }
        for (const auto& [instrument, unused] : instruments) {
            (void)unused;
            v.positions.push_back(pos(d::InstrumentId{instrument},
                                      net_position(d::InstrumentId{instrument}).value(),
                                      d::PositionSource::INTERNAL, clock_.peek()));
        }
        return v;
    }

    // The venue's view through the read-only query; nullopt if unreachable.
    std::optional<rc::StateView> external()
    {
        auto answer = matcher_->query_venue();
        if (const E* error = std::get_if<E>(&answer)) {
            last_query_error_ = *error;
            return std::nullopt;
        }
        last_query_error_.reset();
        const ad::VenueView& venue = std::get<ad::VenueView>(answer);
        rc::StateView v{venue_source, venue.as_of, {}, {}};
        for (const ad::VenueOrder& o : venue.orders) {
            v.orders.push_back(rc::OrderRecord{o.client_order_id, o.instrument, o.side, o.ordered,
                                               o.state, o.filled});
        }
        for (const ad::VenuePosition& p : venue.positions) {
            v.positions.push_back(
                pos(p.instrument, p.net.value(), d::PositionSource::EXTERNAL, venue.as_of));
        }
        return v;
    }

    // Reconciles and applies the resulting trading input, if any.
    rc::ReconciliationOutcome reconcile()
    {
        const rc::StateView in = internal();
        const std::optional<rc::StateView> out = external();
        rc::ReconciliationOutcome outcome = recon_->reconcile(in, out);
        const auto input =
            rc::trading_input_for(outcome, trading_.reachable_state(), clock_.peek());
        last_trading_input_ = input;
        if (input) {
            last_transition_ = apply_trading(*input);
        }
        return outcome;
    }

    // Applies the planned resolutions; returns how many were applied.
    std::size_t resolve()
    {
        const auto out = external();
        if (!out) {
            return 0;
        }
        const auto plan = rc::plan_resolutions(internal(), *out, clock_.peek());
        for (const rc::OrderResolution& step_input : plan) {
            (void)apply(step_input.client_order_id.value(), step_input.input);
        }
        return plan.size();
    }

    const std::optional<d::TradingInput>& last_trading_input() const { return last_trading_input_; }
    const std::optional<d::TradingTransition>& last_transition() const { return last_transition_; }

  private:
    a::MemoryJournal journal_;
    d::ManualClock clock_;
    r::RiskEngine rms_;
    std::optional<ad::SimulatedMatcher> matcher_;
    CountingPort port_;
    std::optional<rc::ReconciliationEngine> recon_;
    d::TradingStateMachine trading_;
    std::map<std::uint64_t, d::OrderStateMachine> machines_;
    std::vector<d::OrderEvent> delivered_;
    std::optional<r::RiskEvaluationResult> last_result_;
    std::optional<E> last_query_error_;
    std::optional<d::TradingInput> last_trading_input_;
    std::optional<d::TradingTransition> last_transition_;
};

bool rejected_for_reconciliation(const r::RiskEvaluationResult& res)
{
    return res.status == r::EvaluationStatus::REJECTED && !res.request.has_value() &&
           res.decision.has_value() && res.decision->primary_code().has_value() &&
           (*res.decision->primary_code() == Code::RMS_RECONCILIATION_REQUIRED ||
            std::find(res.decision->secondary_codes().begin(),
                      res.decision->secondary_codes().end(),
                      Code::RMS_RECONCILIATION_REQUIRED) != res.decision->secondary_codes().end());
}

// ---------------------------------------------------------------------------
// MATCH and the human enable
// ---------------------------------------------------------------------------

void test_match_requires_human_enable()
{
    // Identical views: MATCH with no details; the result carries both sources
    // and the clock reading.
    {
        EngineEnv env;
        const auto internal = internal_view(
            {rec(1, S::FILLED, 100, 100), rec(2, S::ACKNOWLEDGED, 50, 0)}, {{inst_a, 100}});
        const auto external = external_view(
            {rec(1, S::FILLED, 100, 100), rec(2, S::ACKNOWLEDGED, 50, 0)}, {{inst_a, 100}});
        const auto o = env.run(internal, external);
        check(is_match(o), "identical views MATCH, got " + describe(o));
        if (o.has_value()) {
            check(o.result().details().empty() && o.result().internal_source() == platform_source &&
                      o.result().external_source() == venue_source && o.result().as_of() == at(0),
                  "MATCH result: no details, both sources, as_of the clock reading");
            check(o.result().header().id() == d::ContractId{70'000} &&
                      o.result().header().producer() == d::ProducerId{88} &&
                      o.result().header().sequence() == d::SequenceNumber{1},
                  "MATCH result uses the engine identity");
        }
        // MATCH in RECONCILING: RECONCILIATION_MATCH only; the state stays
        // RECONCILING until the human enable.
        auto m = reconciling_machine();
        const auto input = rc::trading_input_for(o, State::RECONCILING, at(0));
        check(input == d::TradingInput::signal(TrE::RECONCILIATION_MATCH, at(0)),
              "MATCH in RECONCILING gives RECONCILIATION_MATCH");
        (void)m.apply(*input);
        check(m.reachable_state() == State::RECONCILING && m.reconciliation_matched(),
              "after MATCH the state is still RECONCILING (human enable required)");
        const auto enabled = m.apply(d::TradingInput::mode_request(
            TrE::HUMAN_ENABLE, operator_id, d::GlobalTradingState::PAPER, at(1)));
        check(enabled.outcome == d::TradingTransitionOutcome::APPLIED &&
                  m.reachable_state() == State::PAPER,
              "human enable after MATCH moves to PAPER");
        auto shadow = reconciling_machine();
        (void)shadow.apply(*input);
        (void)shadow.apply(d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id,
                                                         d::GlobalTradingState::SHADOW, at(1)));
        check(shadow.reachable_state() == State::SHADOW, "human enable after MATCH to SHADOW");
        // MATCH never enables by itself, in any state.
        for (const State s : d::all_reachable_trading_states) {
            if (s != State::RECONCILING) {
                check(!rc::trading_input_for(o, s, at(0)).has_value(),
                      "MATCH outside RECONCILING gives no input");
            }
        }
    }

    // Human enable without a MATCH fails closed (HALTED).
    {
        auto m = reconciling_machine();
        const auto t = m.apply(d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id,
                                                             d::GlobalTradingState::PAPER, at(1)));
        check(t.outcome == d::TradingTransitionOutcome::INVALID &&
                  t.invalid_reason == d::TradingInvalidReason::RECONCILIATION_MATCH_MISSING &&
                  m.reachable_state() == State::HALTED,
              "human enable without MATCH is invalid and halts");
    }

    // With the full harness: RMS keeps rejecting after MATCH until the enable.
    {
        Harness h{false};
        const d::Timestamp now = h.clock().peek();
        (void)h.apply_trading(d::TradingInput::signal(TrE::CONFIG_LOADED, now));
        (void)h.apply_trading(d::TradingInput::signal(TrE::SELF_TESTS_PASSED, now));
        (void)h.apply_trading(d::TradingInput::signal(TrE::WARMUP_COMPLETE, now));
        check(rejected_for_reconciliation(h.evaluate(1, d::Side::BUY, 10)),
              "RMS rejects in RECONCILING before MATCH");
        check(is_match(h.reconcile()), "harness: MATCH on empty views");
        h.set_time(1 * ms);
        check(rejected_for_reconciliation(h.evaluate(2, d::Side::BUY, 10)),
              "RMS rejects in RECONCILING after MATCH, before the human enable");
        (void)h.enable(d::GlobalTradingState::PAPER);
        h.set_time(2 * ms);
        const auto approved = h.evaluate(3, d::Side::BUY, 10);
        check(approved.status == r::EvaluationStatus::APPROVED && approved.request.has_value(),
              "RMS approves after MATCH and the human enable");
    }

    // A clean PAPER session reconciles to MATCH and stays in PAPER.
    {
        Harness h;
        const auto id = h.order(1, d::Side::BUY, 100,
                                script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 40),
                                           fill(3 * ms, T::FULL_FILL, 60)}));
        check(id.has_value(), "clean session: order sent");
        h.set_time(5 * ms);
        expect_accepted(h.step(), "clean session: step");
        check(id && h.machine(*id).state() == S::FILLED, "clean session: order FILLED");
        const auto o = h.reconcile();
        check(is_match(o), "clean session: MATCH in PAPER, got " + describe(o));
        check(!h.last_trading_input().has_value() && h.trading().reachable_state() == State::PAPER,
              "clean session: no trading input, still PAPER");
    }
}

// ---------------------------------------------------------------------------
// Each discrepancy kind => HALTED
// ---------------------------------------------------------------------------

struct KindCase {
    std::string_view name;
    rc::StateView internal;
    rc::StateView external;
    std::vector<d::Discrepancy> expected;
};

std::vector<KindCase> kind_cases()
{
    std::vector<KindCase> cases;
    cases.push_back(KindCase{"POSITION_MISMATCH",
                             internal_view({}, {{inst_a, 10}}),
                             external_view({}, {}),
                             {disc(inst_a, K::POSITION_MISMATCH, 10, 0)}});
    cases.push_back(KindCase{"ORDER_MISSING_INTERNALLY",
                             internal_view({}),
                             external_view({rec(7, S::ACKNOWLEDGED, 5, 0)}),
                             {disc(inst_a, K::ORDER_MISSING_INTERNALLY, 0, 5)}});
    cases.push_back(KindCase{"ORDER_MISSING_EXTERNALLY",
                             internal_view({rec(7, S::ACKNOWLEDGED, 5, 0)}),
                             external_view({}),
                             {disc(inst_a, K::ORDER_MISSING_EXTERNALLY, 5, 0)}});
    cases.push_back(KindCase{"ORDER_STATE_MISMATCH",
                             internal_view({rec(7, S::ACKNOWLEDGED, 5, 0)}),
                             external_view({rec(7, S::CANCELLED, 5, 0)}),
                             {disc(inst_a, K::ORDER_STATE_MISMATCH, 0, 0)}});
    cases.push_back(KindCase{"FILL_MISMATCH",
                             internal_view({rec(7, S::PARTIALLY_FILLED, 100, 30)}),
                             external_view({rec(7, S::PARTIALLY_FILLED, 100, 50)}),
                             {disc(inst_a, K::FILL_MISMATCH, 30, 50)}});
    return cases;
}

void test_each_kind_halts()
{
    std::map<K, bool> seen;
    for (const KindCase& c : kind_cases()) {
        const std::string name{c.name};
        EngineEnv env;
        const auto o = env.run(c.internal, c.external);
        check(o.has_value() && o.result().status() == d::ReconciliationStatus::MISMATCH,
              name + ": MISMATCH, got " + describe(o));
        if (!o.has_value()) {
            continue;
        }
        check(o.result().details() == c.expected, name + ": exactly the expected discrepancy");
        for (const auto& x : o.result().details()) {
            seen[x.kind] = true;
        }

        // RECONCILING: RECONCILIATION_MISMATCH => HALTED.
        auto m = reconciling_machine();
        const auto in_recon = rc::trading_input_for(o, State::RECONCILING, at(0));
        check(in_recon == d::TradingInput::signal(TrE::RECONCILIATION_MISMATCH, at(0)),
              name + ": RECONCILING gives RECONCILIATION_MISMATCH");
        const auto t = m.apply(*in_recon);
        check(t.outcome == d::TradingTransitionOutcome::APPLIED &&
                  m.reachable_state() == State::HALTED,
              name + ": RECONCILING -> HALTED");

        // PAPER and SHADOW: the fail-closed trigger with its cause => HALTED.
        for (const auto mode : {d::GlobalTradingState::PAPER, d::GlobalTradingState::SHADOW}) {
            auto op = operating_machine(mode);
            const auto input = rc::trading_input_for(o, op.reachable_state(), at(0));
            check(input ==
                      d::TradingInput::trigger(d::FailClosedCause::RECONCILIATION_MISMATCH, at(0)),
                  name + ": operating mode gives FAIL_CLOSED_TRIGGER(RECONCILIATION_MISMATCH)");
            const auto t2 = op.apply(*input);
            check(t2.outcome == d::TradingTransitionOutcome::APPLIED &&
                      op.reachable_state() == State::HALTED,
                  name + ": operating mode -> HALTED");
        }
    }
    check(seen.size() == 5, "all five DiscrepancyKind values produced");

    // The same kinds from the full harness with a halted outcome.
    Harness h;
    const auto id = h.order(1, d::Side::BUY, 100,
                            script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 40)}));
    h.set_time(1 * ms);
    expect_accepted(h.step(), "harness mismatch: ack delivered");
    h.set_time(3 * ms);
    // The partial fill is due but not collected: the venue has it, the
    // platform does not.
    const auto o = h.reconcile();
    check(o.has_value() && o.result().status() == d::ReconciliationStatus::MISMATCH,
          "harness: uncollected fill is a MISMATCH");
    if (o.has_value() && id) {
        const std::vector<d::Discrepancy> expected{disc(inst_a, K::FILL_MISMATCH, 0, 40),
                                                   disc(inst_a, K::ORDER_STATE_MISMATCH, 0, 40),
                                                   disc(inst_a, K::POSITION_MISMATCH, 0, 40)};
        check(o.result().details() == expected,
              "harness: fill, state, and position discrepancies in order");
    }
    check(h.trading().reachable_state() == State::HALTED &&
              h.last_trading_input() ==
                  d::TradingInput::trigger(d::FailClosedCause::RECONCILIATION_MISMATCH,
                                           h.clock().peek()),
          "harness: MISMATCH in PAPER halts via the trigger");
}

// ---------------------------------------------------------------------------
// Order and position rules
// ---------------------------------------------------------------------------

void test_order_rules()
{
    // Never-sent internal orders are not expected externally.
    for (const S s : {S::INTENT_RECEIVED, S::RMS_REJECTED, S::RISK_APPROVED}) {
        EngineEnv env;
        check(is_match(env.run(internal_view({rec(1, s, 10, 0)}), external_view({}))),
              "never-sent order " + std::string{d::to_string(s)} + " is not expected externally");
        EngineEnv env2;
        const auto o = env2.run(internal_view({rec(1, s, 10, 0)}),
                                external_view({rec(1, S::ACKNOWLEDGED, 10, 0)}));
        check(o.has_value() && o.result().details() == std::vector<d::Discrepancy>{disc(
                                                           inst_a, K::ORDER_STATE_MISMATCH, 0, 0)},
              "venue order the platform never sent is ORDER_STATE_MISMATCH");
    }

    // Every sent, non-settled internal state never matches, even when the
    // venue agrees on quantities.
    for (const S s : {S::SUBMISSION_PENDING, S::SUBMITTED_UNKNOWN, S::CANCEL_REQUESTED,
                      S::CANCEL_PENDING, S::RECONCILIATION_REQUIRED}) {
        EngineEnv env;
        const auto o = env.run(internal_view({rec(1, s, 10, 0)}),
                               external_view({rec(1, S::ACKNOWLEDGED, 10, 0)}));
        check(o.has_value() && o.result().details() == std::vector<d::Discrepancy>{disc(
                                                           inst_a, K::ORDER_STATE_MISMATCH, 0, 0)},
              "unsettled internal state " + std::string{d::to_string(s)} +
                  " is ORDER_STATE_MISMATCH");
        EngineEnv env2;
        const auto o2 = env2.run(internal_view({rec(1, s, 10, 0)}), external_view({}));
        check(o2.has_value() &&
                  o2.result().details() ==
                      std::vector<d::Discrepancy>{disc(inst_a, K::ORDER_MISSING_EXTERNALLY, 10, 0)},
              "sent order " + std::string{d::to_string(s)} + " missing externally");
    }

    // Every settled state equal on both sides matches.
    const std::array<std::pair<S, std::int64_t>, 6> settled{{{S::ACKNOWLEDGED, 0},
                                                             {S::PARTIALLY_FILLED, 4},
                                                             {S::FILLED, 10},
                                                             {S::REJECTED, 0},
                                                             {S::CANCELLED, 4},
                                                             {S::EXPIRED, 0}}};
    for (const auto& [s, filled] : settled) {
        EngineEnv env;
        check(is_match(env.run(internal_view({rec(1, s, 10, filled)}),
                               external_view({rec(1, s, 10, filled)}))),
              "settled state " + std::string{d::to_string(s)} + " equal on both sides matches");
    }

    // Terms that differ: one ORDER_STATE_MISMATCH with the ordered
    // quantities; nothing else is compared for that order.
    {
        EngineEnv env;
        const auto o = env.run(internal_view({rec(1, S::FILLED, 10, 10)}),
                               external_view({rec(1, S::ACKNOWLEDGED, 12, 0)}));
        check(o.has_value() &&
                  o.result().details() ==
                      std::vector<d::Discrepancy>{disc(inst_a, K::ORDER_STATE_MISMATCH, 10, 12)},
              "ordered quantity differs: one ORDER_STATE_MISMATCH with ordered quantities");
        EngineEnv env2;
        const auto o2 = env2.run(internal_view({rec(1, S::ACKNOWLEDGED, 10, 0)}),
                                 external_view({rec(1, S::ACKNOWLEDGED, 10, 0, d::Side::SELL)}));
        check(o2.has_value() &&
                  o2.result().details() ==
                      std::vector<d::Discrepancy>{disc(inst_a, K::ORDER_STATE_MISMATCH, 10, 10)},
              "side differs: ORDER_STATE_MISMATCH");
        EngineEnv env3;
        const auto o3 =
            env3.run(internal_view({rec(1, S::ACKNOWLEDGED, 10, 0)}),
                     external_view({rec(1, S::ACKNOWLEDGED, 10, 0, d::Side::BUY, inst_b)}));
        check(o3.has_value() &&
                  o3.result().details() ==
                      std::vector<d::Discrepancy>{disc(inst_a, K::ORDER_STATE_MISMATCH, 10, 10)},
              "instrument differs: ORDER_STATE_MISMATCH on the internal instrument");
    }

    // Fill and state both differ: FILL before STATE.
    {
        EngineEnv env;
        const auto o = env.run(internal_view({rec(1, S::PARTIALLY_FILLED, 10, 4)}),
                               external_view({rec(1, S::FILLED, 10, 10)}));
        check(o.has_value() &&
                  o.result().details() ==
                      std::vector<d::Discrepancy>{disc(inst_a, K::FILL_MISMATCH, 4, 10),
                                                  disc(inst_a, K::ORDER_STATE_MISMATCH, 4, 10)},
              "fill and state mismatch: FILL_MISMATCH then ORDER_STATE_MISMATCH");
    }

    // Ordering: orders by client order ID, then positions by instrument, no
    // matter the input order; an instrument missing on one side is flat.
    {
        const std::vector<rc::OrderRecord> in_orders{rec(9, S::ACKNOWLEDGED, 5, 0),
                                                     rec(3, S::FILLED, 5, 5)};
        const std::vector<rc::OrderRecord> ex_orders{rec(4, S::ACKNOWLEDGED, 6, 0),
                                                     rec(3, S::FILLED, 5, 5)};
        const std::vector<d::Discrepancy> expected{disc(inst_a, K::ORDER_MISSING_INTERNALLY, 0, 6),
                                                   disc(inst_a, K::ORDER_MISSING_EXTERNALLY, 5, 0),
                                                   disc(inst_a, K::POSITION_MISMATCH, 5, 0),
                                                   disc(inst_b, K::POSITION_MISMATCH, 0, -7)};
        EngineEnv env;
        const auto o = env.run(internal_view(in_orders, {{inst_a, 5}}),
                               external_view(ex_orders, {{inst_b, -7}}));
        check(o.has_value() && o.result().details() == expected,
              "discrepancies ordered by order ID, then by instrument; missing position is flat");
        std::vector<rc::OrderRecord> in_rev(in_orders.rbegin(), in_orders.rend());
        std::vector<rc::OrderRecord> ex_rev(ex_orders.rbegin(), ex_orders.rend());
        EngineEnv env2;
        const auto o2 =
            env2.run(internal_view(in_rev, {{inst_a, 5}}), external_view(ex_rev, {{inst_b, -7}}));
        check(o.has_value() && o2.has_value() && o.result() == o2.result(),
              "result does not depend on input order");
    }

    // Explicit zero positions equal an omitted position.
    {
        EngineEnv env;
        check(is_match(env.run(internal_view({}, {{inst_a, 0}}), external_view({}))),
              "explicit flat position equals an omitted one");
    }
}

// ---------------------------------------------------------------------------
// View validation, time rules, and latching
// ---------------------------------------------------------------------------

void test_view_validation()
{
    const auto good_in = internal_view({rec(1, S::ACKNOWLEDGED, 10, 0)});
    const auto good_ex = external_view({rec(1, S::ACKNOWLEDGED, 10, 0)});

    struct Bad {
        std::string_view name;
        rc::StateView internal;
        rc::StateView external;
    };
    std::vector<Bad> bad;
    {
        auto v = good_ex;
        v.source = platform_source;
        bad.push_back(Bad{"same sources", good_in, v});
    }
    {
        auto v = good_in;
        v.source = d::ProducerId{0};
        bad.push_back(Bad{"invalid internal source", v, good_ex});
    }
    {
        auto v = good_ex;
        v.source = d::ProducerId{0};
        bad.push_back(Bad{"invalid external source", good_in, v});
    }
    bad.push_back(Bad{"duplicate internal order ID",
                      internal_view({rec(1, S::ACKNOWLEDGED, 10, 0), rec(1, S::FILLED, 10, 10)}),
                      good_ex});
    bad.push_back(Bad{"duplicate external order ID", good_in,
                      external_view({rec(1, S::ACKNOWLEDGED, 10, 0), rec(1, S::FILLED, 10, 10)})});
    bad.push_back(
        Bad{"invalid order ID", internal_view({rec(0, S::ACKNOWLEDGED, 10, 0)}), good_ex});
    bad.push_back(
        Bad{"invalid instrument",
            internal_view({rec(1, S::ACKNOWLEDGED, 10, 0, d::Side::BUY, d::InstrumentId{0})}),
            good_ex});
    bad.push_back(Bad{"zero ordered", internal_view({rec(1, S::ACKNOWLEDGED, 0, 0)}), good_ex});
    bad.push_back(
        Bad{"negative filled", internal_view({rec(1, S::ACKNOWLEDGED, 10, -1)}), good_ex});
    bad.push_back(Bad{"filled above ordered", good_in, external_view({rec(1, S::FILLED, 10, 11)})});
    for (const S s : {S::INTENT_RECEIVED, S::RMS_REJECTED, S::RISK_APPROVED, S::SUBMISSION_PENDING,
                      S::SUBMITTED_UNKNOWN, S::CANCEL_REQUESTED, S::CANCEL_PENDING,
                      S::RECONCILIATION_REQUIRED}) {
        bad.push_back(
            Bad{"external state not observable", good_in, external_view({rec(1, s, 10, 0)})});
    }
    {
        auto v = good_in;
        v.positions.push_back(pos(inst_a, 1, d::PositionSource::EXTERNAL, at(0)));
        bad.push_back(Bad{"internal view with an EXTERNAL snapshot", v, good_ex});
    }
    {
        auto v = good_ex;
        v.positions.push_back(pos(inst_a, 1, d::PositionSource::INTERNAL, at(0)));
        bad.push_back(Bad{"external view with an INTERNAL snapshot", good_in, v});
    }
    bad.push_back(Bad{"duplicate position instrument",
                      internal_view({}, {{inst_a, 1}, {inst_a, 1}}), external_view({})});

    for (const Bad& b : bad) {
        EngineEnv env;
        expect_outcome_error(env.run(b.internal, b.external), RE::VIEW_INVALID, b.name);
        check(!env.engine->failed(), std::string{b.name} + ": does not latch");
        check(is_match(env.run(good_in, good_ex)), std::string{b.name} + ": engine still works");
        check(env.engine->results_produced() == 1u,
              std::string{b.name} + ": the error consumed no identity");
    }

    // Missing external view.
    EngineEnv env;
    expect_outcome_error(env.run(good_in, std::nullopt), RE::EXTERNAL_UNAVAILABLE,
                         "no external view");
    check(!env.engine->failed(), "EXTERNAL_UNAVAILABLE does not latch");
}

void test_time_rules()
{
    // max_view_age is 1 s. The clock reads at(10 s).
    const auto now = at(10 * sec);
    const auto run = [&](d::Timestamp in_as_of, d::Timestamp ex_as_of,
                         std::optional<d::Timestamp> pos_as_of = std::nullopt) {
        EngineEnv env;
        env.clock.set_time(now);
        auto in = internal_view({}, {}, in_as_of);
        if (pos_as_of) {
            in.positions.push_back(pos(inst_a, 0, d::PositionSource::INTERNAL, *pos_as_of));
        }
        return env.run(in, external_view({}, {}, ex_as_of));
    };
    check(is_match(run(now, now)), "views at the clock reading are fresh");
    check(is_match(run(at(9 * sec), at(9 * sec))), "age exactly max_view_age is fresh");
    expect_outcome_error(run(at(9 * sec - 1), now), RE::VIEW_STALE, "internal 1 ns too old");
    expect_outcome_error(run(now, at(9 * sec - 1)), RE::VIEW_STALE, "external 1 ns too old");
    expect_outcome_error(run(at(10 * sec + 1), now), RE::VIEW_FROM_FUTURE, "internal from future");
    expect_outcome_error(run(now, at(10 * sec + 1)), RE::VIEW_FROM_FUTURE, "external from future");
    expect_outcome_error(run(now, now, at(9 * sec - 1)), RE::VIEW_STALE, "stale position snapshot");
    expect_outcome_error(run(now, now, at(10 * sec + 1)), RE::VIEW_FROM_FUTURE,
                         "position snapshot from future");
    // The oldest representable time against a late clock: the age overflows
    // and is treated as stale.
    {
        EngineEnv env;
        env.clock.set_time(d::Timestamp{std::numeric_limits<std::int64_t>::max()});
        const auto o =
            env.run(internal_view({}, {}, d::Timestamp{std::numeric_limits<std::int64_t>::min()}),
                    external_view({}, {}, d::Timestamp{std::numeric_limits<std::int64_t>::max()}));
        expect_outcome_error(o, RE::VIEW_STALE, "age overflow is stale");
    }
    // A zero max_view_age accepts only views at the clock reading.
    {
        d::ManualClock clock{now};
        auto engine = rc::ReconciliationEngine::create(clock, recon_identity,
                                                       rc::ReconciliationPolicy{d::Duration{0}});
        check(engine.has_value(), "zero max_view_age is allowed");
        check(is_match(engine->reconcile(internal_view({}, {}, now), external_view({}, {}, now))),
              "zero max_view_age: current views match");
        expect_outcome_error(
            engine->reconcile(internal_view({}, {}, at(10 * sec - 1)), external_view({}, {}, now)),
            RE::VIEW_STALE, "zero max_view_age: 1 ns old is stale");
    }
}

void test_engine_latching()
{
    d::ManualClock clock{at(0)};
    check(!rc::ReconciliationEngine::create(
               clock, rc::EngineIdentity{d::ProducerId{0}, d::ContractId{1}, d::SequenceNumber{1}},
               recon_policy)
               .has_value(),
          "create refuses an invalid producer");
    check(!rc::ReconciliationEngine::create(
               clock, rc::EngineIdentity{d::ProducerId{1}, d::ContractId{0}, d::SequenceNumber{1}},
               recon_policy)
               .has_value(),
          "create refuses an invalid first contract ID");
    check(!rc::ReconciliationEngine::create(
               clock, rc::EngineIdentity{d::ProducerId{1}, d::ContractId{1}, d::SequenceNumber{0}},
               recon_policy)
               .has_value(),
          "create refuses an invalid first sequence");
    check(!rc::ReconciliationEngine::create(clock, recon_identity,
                                            rc::ReconciliationPolicy{d::Duration{-1}})
               .has_value(),
          "create refuses a negative max_view_age");

    // Clock regression latches; every later call is ENGINE_FAILED.
    {
        EngineEnv env;
        env.clock.set_time(at(5 * sec));
        check(is_match(
                  env.run(internal_view({}, {}, at(5 * sec)), external_view({}, {}, at(5 * sec)))),
              "first reading accepted");
        env.clock.set_time(at(5 * sec - 1));
        expect_outcome_error(
            env.run(internal_view({}, {}, at(4 * sec)), external_view({}, {}, at(4 * sec))),
            RE::CLOCK_REGRESSION, "earlier reading");
        check(env.engine->failed() && env.engine->failure() == RE::CLOCK_REGRESSION,
              "CLOCK_REGRESSION latches");
        env.clock.set_time(at(6 * sec));
        expect_outcome_error(
            env.run(internal_view({}, {}, at(6 * sec)), external_view({}, {}, at(6 * sec))),
            RE::ENGINE_FAILED, "after the latch");
        expect_outcome_error(env.run(internal_view({}, {}, at(6 * sec)), std::nullopt),
                             RE::ENGINE_FAILED, "after the latch, even without a view");
        check(env.engine->results_produced() == 1u, "no result after the latch");
    }

    // An equal reading is not a regression.
    {
        EngineEnv env;
        check(is_match(env.run(internal_view({}), external_view({}))) &&
                  is_match(env.run(internal_view({}), external_view({}))),
              "equal readings are accepted");
    }

    // Identity: consecutive IDs and sequences; exhaustion latches after the
    // last value is used.
    {
        EngineEnv env;
        const auto o1 = env.run(internal_view({}), external_view({}));
        const auto o2 = env.run(internal_view({}), external_view({}));
        check(o1.has_value() && o2.has_value() &&
                  o2.result().header().id().value() == o1.result().header().id().value() + 1u &&
                  o2.result().header().sequence().value() ==
                      o1.result().header().sequence().value() + 1u,
              "consecutive results take consecutive IDs and sequences");
    }
    {
        d::ManualClock c{at(0)};
        auto engine = rc::ReconciliationEngine::create(
            c,
            rc::EngineIdentity{d::ProducerId{88},
                               d::ContractId{std::numeric_limits<std::uint64_t>::max()},
                               d::SequenceNumber{1}},
            recon_policy);
        const auto first = engine->reconcile(internal_view({}), external_view({}));
        check(first.has_value() &&
                  first.result().header().id().value() == std::numeric_limits<std::uint64_t>::max(),
              "the last contract ID is used");
        expect_outcome_error(engine->reconcile(internal_view({}), external_view({})),
                             RE::IDENTITY_EXHAUSTED, "contract IDs exhausted");
        check(engine->failure() == RE::IDENTITY_EXHAUSTED, "IDENTITY_EXHAUSTED latches");
    }
    {
        d::ManualClock c{at(0)};
        auto engine = rc::ReconciliationEngine::create(
            c,
            rc::EngineIdentity{d::ProducerId{88}, d::ContractId{1},
                               d::SequenceNumber{std::numeric_limits<std::uint64_t>::max()}},
            recon_policy);
        check(engine->reconcile(internal_view({}), external_view({})).has_value(),
              "the last sequence is used");
        expect_outcome_error(engine->reconcile(internal_view({}), external_view({})),
                             RE::IDENTITY_EXHAUSTED, "sequences exhausted");
    }
}

// ---------------------------------------------------------------------------
// Trading input table
// ---------------------------------------------------------------------------

rc::ReconciliationOutcome match_outcome()
{
    EngineEnv env;
    return env.run(internal_view({}), external_view({}));
}

rc::ReconciliationOutcome mismatch_outcome()
{
    EngineEnv env;
    return env.run(internal_view({}, {{inst_a, 1}}), external_view({}));
}

void test_trading_input_table()
{
    const d::Timestamp t = at(42);
    const auto match = match_outcome();
    const auto mismatch = mismatch_outcome();
    check(is_match(match) && mismatch.has_value() && !is_match(mismatch), "table fixtures");

    for (const State s : d::all_reachable_trading_states) {
        const bool operating = s == State::PAPER || s == State::SHADOW;
        const std::string sn{d::to_string(d::to_global(s))};

        // MATCH.
        const auto m = rc::trading_input_for(match, s, t);
        check(s == State::RECONCILING ? m == d::TradingInput::signal(TrE::RECONCILIATION_MATCH, t)
                                      : !m.has_value(),
              "table MATCH in " + sn);
        // MISMATCH.
        const auto mm = rc::trading_input_for(mismatch, s, t);
        check(mm == (operating
                         ? d::TradingInput::trigger(d::FailClosedCause::RECONCILIATION_MISMATCH, t)
                         : d::TradingInput::signal(TrE::RECONCILIATION_MISMATCH, t)),
              "table MISMATCH in " + sn);
        // Every error.
        for (int v = 0; v < rc::reconciliation_error_count; ++v) {
            const auto error = static_cast<RE>(v);
            const rc::ReconciliationOutcome o{error};
            d::FailClosedCause cause = d::FailClosedCause::RECONCILIATION_MISMATCH;
            if (error == RE::EXTERNAL_UNAVAILABLE) {
                cause = d::FailClosedCause::EXECUTION_DISCONNECT;
            } else if (error == RE::CLOCK_REGRESSION) {
                cause = d::FailClosedCause::TIME_UNRELIABLE;
            }
            const auto got = rc::trading_input_for(o, s, t);
            check(got == (operating ? d::TradingInput::trigger(cause, t)
                                    : d::TradingInput::signal(TrE::RECONCILIATION_UNAVAILABLE, t)),
                  "table " + std::string{rc::to_string(error)} + " in " + sn);
        }
    }

    // Applied to real machines: from RECONCILING, PAPER, and SHADOW every
    // non-MATCH outcome ends HALTED, and nothing ever reaches an operating
    // mode without the human enable.
    std::vector<rc::ReconciliationOutcome> bad_outcomes;
    bad_outcomes.push_back(mismatch);
    for (int v = 0; v < rc::reconciliation_error_count; ++v) {
        bad_outcomes.emplace_back(static_cast<RE>(v));
    }
    for (const auto& o : bad_outcomes) {
        for (int which = 0; which < 3; ++which) {
            auto machine = which == 0   ? reconciling_machine()
                           : which == 1 ? operating_machine(d::GlobalTradingState::PAPER)
                                        : operating_machine(d::GlobalTradingState::SHADOW);
            const auto input = rc::trading_input_for(o, machine.reachable_state(), t);
            check(input.has_value(), "non-MATCH always gives an input");
            const auto tr = machine.apply(*input);
            check(tr.outcome == d::TradingTransitionOutcome::APPLIED &&
                      machine.reachable_state() == State::HALTED,
                  "non-MATCH " + describe(o) + " halts (APPLIED row)");
        }
    }
    // Other states fail closed on the reconciliation events and never enable.
    for (const auto& o : bad_outcomes) {
        auto boot = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0));
        (void)boot.apply(*rc::trading_input_for(o, boot.reachable_state(), t));
        check(boot.reachable_state() == State::DISABLED,
              "outcome in BOOT fails closed to DISABLED");
        auto halted = reconciling_machine();
        (void)halted.apply(d::TradingInput::signal(TrE::RECONCILIATION_MISMATCH, t));
        (void)halted.apply(*rc::trading_input_for(o, halted.reachable_state(), t));
        check(halted.reachable_state() == State::HALTED, "outcome in HALTED stays HALTED");
    }
}

// ---------------------------------------------------------------------------
// Order resolution
// ---------------------------------------------------------------------------

d::OrderTerms terms_of(std::int64_t quantity)
{
    return d::OrderTerms::create(inst_a, d::StrategyId{5}, d::Side::BUY, d::Quantity{quantity},
                                 d::OrderType::LIMIT, px(price_units), d::TimeInForce::DAY)
        .value();
}

// An order in SUBMITTED_UNKNOWN (unknown send) or RECONCILIATION_REQUIRED
// (acked, then disconnect).
d::OrderStateMachine unresolved_machine(std::uint64_t id, S target)
{
    auto m = d::OrderStateMachine::create(d::OrderId{id}, terms_of(100), at(0)).value();
    (void)m.apply(d::OrderInput::signal(TE::RMS_APPROVE, at(0)));
    (void)m.apply(d::OrderInput::signal(TE::SEND_ACCEPTED, at(0)));
    if (target == S::SUBMITTED_UNKNOWN) {
        (void)m.apply(d::OrderInput::signal(TE::SEND_OUTCOME_UNKNOWN, at(1)));
    } else {
        (void)m.apply(d::OrderInput::signal(TE::ACK, at(1)));
        (void)m.apply(d::OrderInput::signal(TE::DISCONNECT, at(2)));
    }
    check(m.state() == target, "fixture order reaches " + std::string{d::to_string(target)});
    return m;
}

rc::OrderRecord record_of(const d::OrderStateMachine& m)
{
    return rc::OrderRecord{m.client_order_id(), m.terms().instrument(),
                           m.terms().side(),    m.ordered_quantity(),
                           m.state(),           m.cumulative_filled()};
}

void test_resolution()
{
    const std::array<std::pair<S, std::int64_t>, 6> targets{{{S::ACKNOWLEDGED, 0},
                                                             {S::PARTIALLY_FILLED, 40},
                                                             {S::FILLED, 100},
                                                             {S::REJECTED, 0},
                                                             {S::CANCELLED, 40},
                                                             {S::EXPIRED, 0}}};
    const d::Timestamp t = at(9);

    // RECONCILIATION_REQUIRED: RECONCILIATION_RESOLVED to the venue's state.
    for (const auto& [target, filled] : targets) {
        const std::string tn{d::to_string(target)};
        auto m = unresolved_machine(1, S::RECONCILIATION_REQUIRED);
        const auto ext = rec(1, target, 100, filled);
        const auto input = rc::resolution_input(record_of(m), ext, t);
        check(input == d::OrderInput::resolution(target, d::Quantity{filled}, t),
              "RECONCILIATION_REQUIRED -> " + tn + ": RECONCILIATION_RESOLVED input");
        if (!input) {
            continue;
        }
        const auto tr = m.apply(*input);
        check(tr.outcome == d::TransitionOutcome::APPLIED && m.state() == target &&
                  m.cumulative_filled() == d::Quantity{filled},
              "RECONCILIATION_REQUIRED resolved to " + tn);
        EngineEnv env;
        check(is_match(env.run(internal_view({record_of(m)}), external_view({ext}))),
              "after resolution to " + tn + " the order reconciles");
    }

    // SUBMITTED_UNKNOWN: the authoritative query events.
    const std::map<S, TE> query{{S::ACKNOWLEDGED, TE::QUERY_FOUND_WORKING},
                                {S::PARTIALLY_FILLED, TE::QUERY_FOUND_PARTIALLY_FILLED},
                                {S::FILLED, TE::QUERY_FOUND_FILLED},
                                {S::REJECTED, TE::QUERY_FOUND_REJECTED}};
    for (const auto& [target, filled] : targets) {
        const std::string tn{d::to_string(target)};
        auto m = unresolved_machine(1, S::SUBMITTED_UNKNOWN);
        const auto input = rc::resolution_input(record_of(m), rec(1, target, 100, filled), t);
        const auto q = query.find(target);
        if (q == query.end()) {
            check(!input.has_value(), "SUBMITTED_UNKNOWN with venue " + tn + ": no query event");
            continue;
        }
        check(input == d::OrderInput::query_result(q->second, d::Quantity{filled}, t),
              "SUBMITTED_UNKNOWN with venue " + tn + ": the query event");
        if (input) {
            const auto tr = m.apply(*input);
            check(tr.outcome == d::TransitionOutcome::APPLIED && m.state() == target,
                  "SUBMITTED_UNKNOWN resolved to " + tn);
        }
    }

    // Nothing to resolve.
    {
        const auto m = unresolved_machine(1, S::RECONCILIATION_REQUIRED);
        const auto in = record_of(m);
        check(!rc::resolution_input(in, rec(2, S::FILLED, 100, 100), t), "different ID");
        check(!rc::resolution_input(in, rec(1, S::FILLED, 100, 100, d::Side::BUY, inst_b), t),
              "different instrument");
        check(!rc::resolution_input(in, rec(1, S::FILLED, 100, 100, d::Side::SELL), t),
              "different side");
        check(!rc::resolution_input(in, rec(1, S::FILLED, 90, 90), t), "different ordered");
        check(!rc::resolution_input(in, rec(1, S::SUBMITTED_UNKNOWN, 100, 0), t),
              "unobservable external state");
        check(!rc::resolution_input(in, rec(1, S::RECONCILIATION_REQUIRED, 100, 0), t),
              "unobservable external state (RECONCILIATION_REQUIRED)");
        check(!rc::resolution_input(in, rec(1, S::FILLED, 100, 101), t), "filled above ordered");
        check(!rc::resolution_input(in, rec(1, S::ACKNOWLEDGED, 100, -1), t), "negative filled");
        for (const S s : {S::ACKNOWLEDGED, S::FILLED, S::SUBMISSION_PENDING, S::CANCEL_PENDING,
                          S::INTENT_RECEIVED}) {
            check(!rc::resolution_input(rec(1, s, 100, 0), rec(1, S::ACKNOWLEDGED, 100, 0), t),
                  "internal " + std::string{d::to_string(s)} + " is not resolved");
        }
    }

    // plan_resolutions: in internal order; missing, duplicate, and settled
    // orders skipped.
    {
        const auto internal = internal_view(
            {rec(5, S::RECONCILIATION_REQUIRED, 10, 0), rec(1, S::RECONCILIATION_REQUIRED, 10, 0),
             rec(2, S::SUBMITTED_UNKNOWN, 10, 0), rec(3, S::ACKNOWLEDGED, 10, 0),
             rec(4, S::RECONCILIATION_REQUIRED, 10, 0)});
        const auto external =
            external_view({rec(1, S::FILLED, 10, 10), rec(2, S::ACKNOWLEDGED, 10, 0),
                           rec(3, S::ACKNOWLEDGED, 10, 0), rec(5, S::FILLED, 10, 10),
                           rec(5, S::CANCELLED, 10, 0)});
        const auto plan = rc::plan_resolutions(internal, external, t);
        const std::vector<rc::OrderResolution> expected{
            {d::OrderId{1}, d::OrderInput::resolution(S::FILLED, d::Quantity{10}, t)},
            {d::OrderId{2},
             d::OrderInput::query_result(TE::QUERY_FOUND_WORKING, d::Quantity{0}, t)}};
        check(plan == expected, "plan_resolutions: resolvable orders only, in internal order");
        const auto dup_internal = internal_view(
            {rec(1, S::RECONCILIATION_REQUIRED, 10, 0), rec(1, S::RECONCILIATION_REQUIRED, 10, 0)});
        check(rc::plan_resolutions(dup_internal, external, t).empty(),
              "plan_resolutions skips a duplicated internal ID");
    }

    // An order the venue does not know stays unresolved and blocking.
    {
        const auto m = unresolved_machine(1, S::SUBMITTED_UNKNOWN);
        check(rc::plan_resolutions(internal_view({record_of(m)}), external_view({}), t).empty(),
              "not-found order is not auto-resolved");
    }
}

void test_unresolved_count()
{
    std::vector<rc::OrderRecord> orders;
    for (const S s : d::all_order_states) {
        orders.push_back(rec(static_cast<std::uint64_t>(s) + 1u, s, 10, 0));
    }
    check(rc::unresolved_order_count(orders) == 2u,
          "exactly SUBMITTED_UNKNOWN and RECONCILIATION_REQUIRED are unresolved");
    check(rc::unresolved_order_count(std::span<const rc::OrderRecord>{}) == 0u, "empty count");
}

// ---------------------------------------------------------------------------
// Encoding and determinism
// ---------------------------------------------------------------------------

// Independent encoder written from the documented layout.
std::vector<std::uint8_t> oracle_encode(const d::ReconciliationResult& res)
{
    std::vector<std::uint8_t> out;
    const auto le = [&](std::uint64_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) {
            out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
        }
    };
    le(1, 1);
    le(res.header().id().value(), 8);
    le(res.header().producer().value(), 8);
    le(res.header().sequence().value(), 8);
    le(static_cast<std::uint64_t>(res.header().produced_at().nanoseconds_since_epoch()), 8);
    le(static_cast<std::uint64_t>(res.status()), 1);
    le(res.internal_source().value(), 8);
    le(res.external_source().value(), 8);
    le(static_cast<std::uint64_t>(res.as_of().nanoseconds_since_epoch()), 8);
    le(res.details().size(), 4);
    for (const auto& x : res.details()) {
        le(x.instrument.value(), 8);
        le(static_cast<std::uint64_t>(x.kind), 1);
        le(static_cast<std::uint64_t>(x.internal_quantity.value()), 8);
        le(static_cast<std::uint64_t>(x.external_quantity.value()), 8);
    }
    return out;
}

std::optional<d::Sha256Digest> oracle_digest(const std::vector<std::uint8_t>& bytes)
{
    a::Sha256 h;
    h.update(std::span<const std::uint8_t>{bytes});
    return h.finish();
}

void test_encoding_and_determinism()
{
    const auto in =
        internal_view({rec(3, S::FILLED, 5, 5), rec(9, S::ACKNOWLEDGED, 5, 0)}, {{inst_a, 5}});
    const auto ext = external_view({rec(3, S::FILLED, 5, 5), rec(4, S::ACKNOWLEDGED, 6, 0)},
                                   {{inst_a, 5}, {inst_b, -7}});

    EngineEnv one;
    EngineEnv two;
    const auto o1 = one.run(in, ext);
    const auto o2 = two.run(in, ext);
    check(o1.has_value() && o2.has_value() && o1.result() == o2.result(),
          "identical inputs give identical results");
    if (!o1.has_value() || !o2.has_value()) {
        return;
    }
    const auto b1 = rc::encode_reconciliation_result(o1.result());
    const auto d1 = rc::reconciliation_result_digest(o1.result());
    const auto d2 = rc::reconciliation_result_digest(o2.result());
    check(b1.has_value() && d1.has_value() && d1 == d2, "identical inputs give identical digests");
    check(b1 && *b1 == oracle_encode(o1.result()), "encoding matches the documented layout");
    // Sizes from the documented field widths: version, four header fields,
    // status, two sources, as_of, count; then per discrepancy instrument,
    // kind, and two quantities.
    constexpr std::size_t fixed_size = 1 + 4 * 8 + 1 + 2 * 8 + 8 + 4;
    constexpr std::size_t per_discrepancy = 8 + 1 + 8 + 8;
    check(b1 && b1->size() == fixed_size + per_discrepancy * o1.result().details().size(),
          "encoding size follows the documented field widths");
    check(d1 == oracle_digest(oracle_encode(o1.result())), "digest is SHA-256 of the encoding");

    // The encoding serves as the payload of a RECONCILIATION_RESULT journal
    // record and reads back unchanged (the journaling itself is
    // orchestration's job).
    if (b1) {
        a::MemoryJournal journal;
        const auto appended = journal.append(a::JournalEntry{
            o1.result().as_of(), d::ProducerId{88}, d::AuditEventType::RECONCILIATION_RESULT, *b1});
        const auto records = journal.read_all();
        check(appended.has_value() && records.has_value() && records.value().size() == 1u &&
                  records.value()[0].type == d::AuditEventType::RECONCILIATION_RESULT &&
                  records.value()[0].payload == *b1,
              "encoded result journals and reads back unchanged");
    }

    // Match results encode too.
    const auto mo = match_outcome();
    const auto mb = rc::encode_reconciliation_result(mo.result());
    check(mb && mb->size() == fixed_size && *mb == oracle_encode(mo.result()), "MATCH encoding");

    // Sensitivity: time, identity, and one quantity unit.
    {
        EngineEnv later;
        later.clock.set_time(at(1));
        const auto o = later.run(in, ext);
        check(o.has_value() && rc::reconciliation_result_digest(o.result()) != d1,
              "one nanosecond later changes the digest");
    }
    {
        EngineEnv env;
        (void)env.run(internal_view({}), external_view({}));
        const auto o = env.run(in, ext);
        check(o.has_value() && rc::reconciliation_result_digest(o.result()) != d1,
              "the next contract ID changes the digest");
    }
    {
        auto ext2 = ext;
        ext2.positions[1] = pos(inst_b, -8, d::PositionSource::EXTERNAL, at(0));
        EngineEnv env;
        const auto o = env.run(in, ext2);
        check(o.has_value() && rc::reconciliation_result_digest(o.result()) != d1,
              "one quantity unit changes the digest");
    }

    // A whole simulated session run twice gives identical results.
    const auto session = []() {
        Harness h;
        const auto id = h.order(1, d::Side::BUY, 100,
                                script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::FULL_FILL, 100)},
                                          {}, ad::SubmitFate::RESPONSES_LOST));
        (void)id;
        h.set_time(3 * ms);
        (void)h.step();
        const auto o = h.reconcile();
        std::vector<std::uint8_t> bytes;
        if (o.has_value()) {
            bytes = *rc::encode_reconciliation_result(o.result());
        }
        return std::make_pair(bytes, h.matcher().digest());
    };
    const auto s1 = session();
    const auto s2 = session();
    check(!s1.first.empty() && s1 == s2, "a simulated session is reproducible byte for byte");
}

// ---------------------------------------------------------------------------
// Simulated venue: script fates, venue view, disconnect
// ---------------------------------------------------------------------------

void test_sim_script_fates()
{
    Harness h;
    auto& m = h.matcher();
    expect_error(m.script_order(d::OrderId{1}, script_of({sig(0, T::SEND_UNKNOWN)}, std::nullopt,
                                                         ad::SubmitFate::RESPONSES_LOST)),
                 E::SCRIPT_MALFORMED, "RESPONSES_LOST with SEND_UNKNOWN");
    expect_error(m.script_order(d::OrderId{2}, script_of({sig(0, T::ACK)}, std::nullopt,
                                                         ad::SubmitFate::REQUEST_LOST)),
                 E::SCRIPT_MALFORMED, "REQUEST_LOST with a response");
    expect_error(
        m.script_order(d::OrderId{3},
                       script_of({}, std::vector<ad::ScriptedEvent>{sig(0, T::CANCEL_CONFIRMED)},
                                 ad::SubmitFate::REQUEST_LOST)),
        E::SCRIPT_MALFORMED, "REQUEST_LOST with a cancel script");
    expect_error(
        m.script_order(d::OrderId{4}, script_of({}, std::nullopt, static_cast<ad::SubmitFate>(9))),
        E::SCRIPT_MALFORMED, "undefined fate");
    expect_accepted(
        m.script_order(d::OrderId{5}, script_of({}, std::nullopt, ad::SubmitFate::REQUEST_LOST)),
        "REQUEST_LOST with no responses");
    expect_accepted(m.script_order(d::OrderId{6}, script_of({sig(0, T::ACK)}, std::nullopt,
                                                            ad::SubmitFate::RESPONSES_LOST)),
                    "RESPONSES_LOST with responses");
    expect_accepted(m.script_order(d::OrderId{7}, script_of({sig(0, T::SEND_UNKNOWN)})),
                    "DELIVERED with SEND_UNKNOWN (unchanged)");
    check(!m.failed(), "script refusals do not latch");

    // RESPONSES_LOST: nothing delivered, the venue has everything.
    {
        Harness g;
        const auto id = g.order(1, d::Side::BUY, 100,
                                script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::FULL_FILL, 100)},
                                          std::nullopt, ad::SubmitFate::RESPONSES_LOST));
        check(id.has_value(), "RESPONSES_LOST order accepted by submit");
        g.set_time(10 * ms);
        expect_accepted(g.step(), "RESPONSES_LOST step");
        check(g.delivered().empty() && g.matcher().events_returned() == 0u &&
                  g.matcher().events_pending() == 0u,
              "RESPONSES_LOST: no event delivered or pending");
        check(g.matcher().digest() == ad::event_sequence_digest(std::span<const d::OrderEvent>{}),
              "RESPONSES_LOST: digest of nothing");
        const auto ext = g.external();
        check(ext && ext->orders == std::vector<rc::OrderRecord>{rec(*id, S::FILLED, 100, 100)},
              "RESPONSES_LOST: venue view shows the fill");
        check(ext && ext->positions.size() == 1u &&
                  ext->positions[0].net_position() == d::Quantity{100},
              "RESPONSES_LOST: venue position");
        check(id && g.machine(*id).state() == S::SUBMISSION_PENDING,
              "RESPONSES_LOST: platform still SUBMISSION_PENDING");
    }

    // REQUEST_LOST: the venue never sees it; a cancel is not scripted.
    {
        Harness g;
        const auto id = g.order(1, d::Side::BUY, 100,
                                script_of({}, std::nullopt, ad::SubmitFate::REQUEST_LOST));
        check(id.has_value(), "REQUEST_LOST order accepted by submit");
        g.set_time(10 * ms);
        expect_accepted(g.step(), "REQUEST_LOST step");
        const auto ext = g.external();
        check(ext && ext->orders.empty() && ext->positions.empty(),
              "REQUEST_LOST: venue view has no order");
        if (id) {
            expect_error(g.matcher().request_cancel(d::OrderId{*id}), E::CANCEL_NOT_SCRIPTED,
                         "REQUEST_LOST: cancel not scripted");
        }
    }
}

void test_sim_venue_view()
{
    Harness h;
    auto& m = h.matcher();
    // Four orders submitted at t0.
    const auto a_id = h.order(1, d::Side::BUY, 100,
                              script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 40),
                                         fill(4 * ms, T::FULL_FILL, 60)}));
    const auto b_id =
        h.order(2, d::Side::SELL, 50,
                script_of({sig(1 * ms, T::ACK), fill(3 * ms, T::PARTIAL_FILL, 20)},
                          std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_CONFIRMED)}),
                inst_b);
    const auto c_id = h.order(3, d::Side::BUY, 30, script_of({sig(1 * ms, T::REJECT)}));
    const auto d_id =
        h.order(4, d::Side::BUY, 10, script_of({sig(1 * ms, T::ACK), sig(5 * ms, T::EXPIRY)}));
    // Late fill after an unsolicited cancel.
    const auto e_id = h.order(5, d::Side::BUY, 10,
                              script_of({sig(1 * ms, T::ACK), sig(2 * ms, T::CANCEL_CONFIRMED),
                                         fill(3 * ms, T::PARTIAL_FILL, 4)}));
    check(a_id && b_id && c_id && d_id && e_id, "venue view: five orders sent");
    if (!(a_id && b_id && c_id && d_id && e_id)) {
        return;
    }
    const auto view_at = [&](std::int64_t offset) {
        h.set_time(offset);
        auto answer = m.query_venue();
        check(std::holds_alternative<ad::VenueView>(answer),
              "venue query at +" + std::to_string(offset / ms) + " ms");
        return std::holds_alternative<ad::VenueView>(answer)
                   ? std::get<ad::VenueView>(answer)
                   : ad::VenueView{d::Timestamp{0}, {}, {}};
    };
    const auto vo = [](std::uint64_t id, d::Side side, std::int64_t ordered, S s,
                       std::int64_t filled, d::InstrumentId inst = inst_a) {
        return ad::VenueOrder{d::OrderId{id},       inst, side,
                              d::Quantity{ordered}, s,    d::Quantity{filled}};
    };
    using BS = d::Side;

    auto v0 = view_at(0);
    check(v0.as_of == at(0) &&
              v0.orders ==
                  std::vector<ad::VenueOrder>{vo(*a_id, BS::BUY, 100, S::ACKNOWLEDGED, 0),
                                              vo(*b_id, BS::SELL, 50, S::ACKNOWLEDGED, 0, inst_b),
                                              vo(*c_id, BS::BUY, 30, S::ACKNOWLEDGED, 0),
                                              vo(*d_id, BS::BUY, 10, S::ACKNOWLEDGED, 0),
                                              vo(*e_id, BS::BUY, 10, S::ACKNOWLEDGED, 0)} &&
              v0.positions.empty(),
          "venue view at submit: all working, no position");

    auto v2 = view_at(2 * ms);
    check(v2.orders ==
              std::vector<ad::VenueOrder>{vo(*a_id, BS::BUY, 100, S::PARTIALLY_FILLED, 40),
                                          vo(*b_id, BS::SELL, 50, S::ACKNOWLEDGED, 0, inst_b),
                                          vo(*c_id, BS::BUY, 30, S::REJECTED, 0),
                                          vo(*d_id, BS::BUY, 10, S::ACKNOWLEDGED, 0),
                                          vo(*e_id, BS::BUY, 10, S::CANCELLED, 0)},
          "venue view at +2 ms");
    check(v2.positions == std::vector<ad::VenuePosition>{{inst_a, d::Quantity{40}}},
          "venue positions at +2 ms");

    h.set_time(3 * ms);
    expect_accepted(h.step(), "venue view: step at +3 ms");
    expect_accepted(h.cancel(*b_id), "cancel B at +3 ms");
    auto v3 = view_at(3 * ms);
    check(v3.orders.size() == 5u &&
              v3.orders[1] == vo(*b_id, BS::SELL, 50, S::PARTIALLY_FILLED, 20, inst_b) &&
              v3.orders[4] == vo(*e_id, BS::BUY, 10, S::CANCELLED, 4),
          "venue view at +3 ms: B partially filled; late fill keeps E CANCELLED");
    check(v3.positions ==
              std::vector<ad::VenuePosition>{{inst_a, d::Quantity{44}}, {inst_b, d::Quantity{-20}}},
          "venue positions at +3 ms: signed, instrument order");

    auto v5 = view_at(5 * ms);
    check(v5.orders ==
              std::vector<ad::VenueOrder>{vo(*a_id, BS::BUY, 100, S::FILLED, 100),
                                          vo(*b_id, BS::SELL, 50, S::CANCELLED, 20, inst_b),
                                          vo(*c_id, BS::BUY, 30, S::REJECTED, 0),
                                          vo(*d_id, BS::BUY, 10, S::EXPIRED, 0),
                                          vo(*e_id, BS::BUY, 10, S::CANCELLED, 4)},
          "venue view at +5 ms");
    check(v5.positions == std::vector<ad::VenuePosition>{{inst_a, d::Quantity{104}},
                                                         {inst_b, d::Quantity{-20}}},
          "venue positions at +5 ms");
    check(view_at(5 * ms) == v5, "the same query twice gives the same view");

    // Delivered events drive the platform to the same state; E's late fill
    // moved it to RECONCILIATION_REQUIRED, which the resolution settles.
    h.set_time(6 * ms);
    expect_accepted(h.step(), "venue view: final step");
    check(h.machine(*e_id).state() == S::RECONCILIATION_REQUIRED,
          "late fill on CANCELLED: platform RECONCILIATION_REQUIRED");
    const auto first = h.reconcile();
    check(first.has_value() && !is_match(first), "unresolved late fill: MISMATCH");
    (void)h.recover();
    check(h.trading().reachable_state() == State::RECONCILING, "operator recovery to RECONCILING");
    check(h.resolve() == 1u, "one resolution planned");
    check(h.machine(*e_id).state() == S::CANCELLED &&
              h.machine(*e_id).cumulative_filled() == d::Quantity{4},
          "E resolved to CANCELLED with 4 filled");
    const auto second_try = h.reconcile();
    check(is_match(second_try), "after resolution: MATCH, got " + describe(second_try));
}

void test_sim_disconnect()
{
    Harness h;
    auto& m = h.matcher();
    const auto a_id = h.order(1, d::Side::BUY, 100,
                              script_of({sig(1 * ms, T::ACK), fill(20 * ms, T::FULL_FILL, 100)}));
    const auto b_id = h.order(2, d::Side::BUY, 50,
                              script_of({sig(1 * ms, T::ACK), fill(60 * ms, T::FULL_FILL, 50)}));
    check(a_id && b_id, "disconnect: two orders sent");
    if (!(a_id && b_id)) {
        return;
    }
    h.set_time(2 * ms);
    expect_accepted(h.step(), "acks delivered");
    check(h.delivered().size() == 2u, "two acks delivered");

    // A third request is approved before the drop and held.
    h.set_time(4 * ms);
    const auto held = h.evaluate(3, d::Side::BUY, 10);
    check(held.status == r::EvaluationStatus::APPROVED && held.request.has_value(),
          "held request approved");

    h.set_time(5 * ms);
    expect_accepted(m.disconnect(), "disconnect at +5 ms");
    check(!m.connected(), "connection down");
    expect_error(m.disconnect(), E::SCRIPT_MALFORMED, "second disconnect");

    h.set_time(10 * ms);
    if (held.request) {
        expect_accepted(
            m.script_order(held.request->client_order_id(), script_of({sig(1 * ms, T::ACK)})),
            "script for the held request");
        expect_error(m.submit(*held.request), E::VENUE_UNREACHABLE, "submit while down");
    }
    expect_error(m.request_cancel(d::OrderId{*a_id}), E::VENUE_UNREACHABLE, "cancel while down");
    const auto down_batch = m.step();
    check(!down_batch.has_value() && down_batch.error() == E::VENUE_UNREACHABLE, "step while down");
    const auto down_query = m.query_venue();
    check(std::holds_alternative<E>(down_query) && std::get<E>(down_query) == E::VENUE_UNREACHABLE,
          "query while down");
    check(!m.failed(), "VENUE_UNREACHABLE does not latch");

    h.set_time(30 * ms);
    expect_accepted(m.reconnect(), "reconnect at +30 ms");
    check(m.connected() && m.events_lost() == 1u && m.events_pending() == 1u,
          "reconnect: A's fill (due +20 ms) lost, B's fill (due +60 ms) kept");
    expect_error(m.reconnect(), E::SCRIPT_MALFORMED, "second reconnect");
    const auto ext = h.external();
    check(ext && ext->orders == std::vector<rc::OrderRecord>{rec(*a_id, S::FILLED, 100, 100),
                                                             rec(*b_id, S::ACKNOWLEDGED, 50, 0)},
          "venue view keeps the lost fill");

    if (held.request) {
        expect_accepted(m.submit(*held.request), "held request accepted after reconnect");
    }
    h.set_time(70 * ms);
    expect_accepted(h.step(), "step after reconnect");
    check(h.delivered().size() == 4u, "B's fill and the held ack delivered after reconnect");
    // Lost events use no identity: IDs and sequences stay contiguous.
    bool contiguous = true;
    for (std::size_t i = 0; i < h.delivered().size(); ++i) {
        contiguous = contiguous && h.delivered()[i].header().id().value() == 50'000u + i &&
                     h.delivered()[i].header().sequence().value() == 1u + i;
    }
    check(contiguous, "delivered events keep contiguous IDs and sequences");
    check(m.digest() == ad::event_sequence_digest(h.delivered()),
          "digest covers delivered events only");
}

void test_sim_clock_and_latch()
{
    for (int which = 0; which < 3; ++which) {
        Harness h;
        auto& m = h.matcher();
        h.set_time(10 * ms);
        check(std::holds_alternative<ad::VenueView>(m.query_venue()), "reading at +10 ms");
        if (which == 2) {
            expect_accepted(m.disconnect(), "disconnect before regression");
        }
        h.set_time(9 * ms);
        std::optional<E> got;
        if (which == 0) {
            const auto q = m.query_venue();
            got = std::holds_alternative<E>(q) ? std::optional<E>{std::get<E>(q)} : std::nullopt;
        } else if (which == 1) {
            got = m.disconnect();
        } else {
            got = m.reconnect();
        }
        expect_error(got, E::CLOCK_REGRESSION, "clock regression in call " + std::to_string(which));
        check(m.failure() == E::CLOCK_REGRESSION, "clock regression latches");
        h.set_time(20 * ms);
        expect_error(m.disconnect(), E::ADAPTER_FAILED, "disconnect after latch");
        expect_error(m.reconnect(), E::ADAPTER_FAILED, "reconnect after latch");
        const auto q = m.query_venue();
        check(std::holds_alternative<E>(q) && std::get<E>(q) == E::ADAPTER_FAILED,
              "query after latch");
    }
}

// ---------------------------------------------------------------------------
// INV-15 end to end
// ---------------------------------------------------------------------------

void test_inv15_timeout()
{
    Harness h;
    // The venue receives the order, acks, and fills it, but every response is
    // lost: the platform sees silence.
    const auto id = h.order(1, d::Side::BUY, 100,
                            script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::FULL_FILL, 100)},
                                      std::nullopt, ad::SubmitFate::RESPONSES_LOST));
    check(id.has_value() && h.port().submits() == 1u, "INV-15: first order sent");
    if (!id) {
        return;
    }
    h.set_time(10 * ms);
    expect_accepted(h.step(), "INV-15: step returns nothing");
    check(h.delivered().empty(), "INV-15: no response");
    h.send_timeout(*id);

    // Timeout never implies "not sent": no path back to a send state.
    {
        auto copy = h.machine(*id);
        const auto t = copy.apply(d::OrderInput::signal(TE::SEND_ACCEPTED, at(11 * ms)));
        check(t.outcome == d::TransitionOutcome::INVALID &&
                  copy.state() == S::RECONCILIATION_REQUIRED,
              "INV-15: SUBMITTED_UNKNOWN cannot be resent");
    }

    // Zero further sends: every new intent is rejected by RMS with
    // RMS_RECONCILIATION_REQUIRED (primary), for either side and instrument.
    std::uint64_t intent = 100;
    for (const auto& [side, instrument] :
         std::vector<std::pair<d::Side, d::InstrumentId>>{{d::Side::BUY, inst_a},
                                                          {d::Side::SELL, inst_a},
                                                          {d::Side::BUY, inst_b},
                                                          {d::Side::SELL, inst_b}}) {
        h.set_time(static_cast<std::int64_t>(intent) * ms);
        const auto sent = h.order(intent, side, 10, script_of({sig(1 * ms, T::ACK)}), instrument);
        const auto& res = *h.last_result();
        check(!sent && res.status == r::EvaluationStatus::REJECTED && !res.request &&
                  res.decision && res.decision->primary_code() == Code::RMS_RECONCILIATION_REQUIRED,
              "INV-15: intent " + std::to_string(intent) +
                  " rejected with primary RMS_RECONCILIATION_REQUIRED");
        ++intent;
    }
    check(h.port().submits() == 1u, "INV-15: zero additional sends while unresolved");

    // Orchestration fails closed on the unknown order state.
    (void)h.apply_trading(
        d::TradingInput::trigger(d::FailClosedCause::ORDER_STATE_UNKNOWN, h.clock().peek()));
    check(h.trading().reachable_state() == State::HALTED, "INV-15: HALTED");
    h.set_time(200 * ms);
    check(rejected_for_reconciliation(h.evaluate(intent++, d::Side::BUY, 10)),
          "INV-15: rejected in HALTED");

    // Recovery requested; reconciling before resolution is a MISMATCH => HALTED.
    (void)h.recover();
    check(h.trading().reachable_state() == State::RECONCILING, "INV-15: recovery to RECONCILING");
    const auto early = h.reconcile();
    check(early.has_value() && !is_match(early) && h.trading().reachable_state() == State::HALTED,
          "INV-15: reconciliation before resolution is MISMATCH -> HALTED");
    check(h.port().submits() == 1u, "INV-15: still no send");

    // Recovery again; resolve from the venue's view, reconcile to MATCH.
    h.set_time(300 * ms);
    (void)h.recover();
    check(h.resolve() == 1u, "INV-15: one resolution from the venue view");
    check(h.machine(*id).state() == S::FILLED &&
              h.machine(*id).cumulative_filled() == d::Quantity{100},
          "INV-15: order resolved to FILLED 100 (QUERY_FOUND_FILLED)");
    const auto matched = h.reconcile();
    check(is_match(matched), "INV-15: MATCH after resolution, got " + describe(matched));
    check(h.trading().reachable_state() == State::RECONCILING &&
              h.trading().reconciliation_matched(),
          "INV-15: MATCH recorded, still RECONCILING");

    // MATCH alone does not resume sending (U4 (c)).
    h.set_time(301 * ms);
    const auto blocked = h.order(intent++, d::Side::SELL, 10, script_of({sig(1 * ms, T::ACK)}));
    check(!blocked && rejected_for_reconciliation(*h.last_result()),
          "INV-15: MATCH without the human enable still blocks");
    check(h.port().submits() == 1u, "INV-15: still exactly one send");

    // The human enable; the next intent is approved and sent (clean resumption).
    (void)h.enable(d::GlobalTradingState::PAPER);
    check(h.trading().reachable_state() == State::PAPER, "INV-15: human enable to PAPER");
    h.set_time(302 * ms);
    const auto resumed = h.order(intent++, d::Side::SELL, 10, script_of({sig(1 * ms, T::ACK)}));
    check(resumed.has_value() && h.port().submits() == 2u,
          "INV-15: clean resumption sends exactly one new order");
    check(h.port().cancels() == 0u, "INV-15: no cancel was sent either");
}

// REQUEST_LOST: the venue never saw the order. Nothing resolves it, so the
// block and HALTED stay (a human classifies the order).
void test_request_lost_stays_blocked()
{
    Harness h;
    const auto id =
        h.order(1, d::Side::BUY, 100, script_of({}, std::nullopt, ad::SubmitFate::REQUEST_LOST));
    check(id.has_value(), "request lost: sent");
    if (!id) {
        return;
    }
    h.set_time(10 * ms);
    expect_accepted(h.step(), "request lost: step");
    h.send_timeout(*id);
    (void)h.apply_trading(
        d::TradingInput::trigger(d::FailClosedCause::ORDER_STATE_UNKNOWN, h.clock().peek()));
    (void)h.recover();
    check(h.resolve() == 0u, "request lost: nothing to resolve");
    const auto o = h.reconcile();
    check(o.has_value() &&
              o.result().details() ==
                  std::vector<d::Discrepancy>{disc(inst_a, K::ORDER_MISSING_EXTERNALLY, 100, 0)},
          "request lost: ORDER_MISSING_EXTERNALLY");
    check(h.trading().reachable_state() == State::HALTED, "request lost: HALTED");
    h.set_time(20 * ms);
    check(!h.order(50, d::Side::BUY, 10, script_of({sig(1 * ms, T::ACK)})) &&
              rejected_for_reconciliation(*h.last_result()) && h.port().submits() == 1u,
          "request lost: still blocked, no further send");
}

// Disconnect end to end: HALTED, UNAVAILABLE while down, resolution after the
// reconnect, MATCH, human enable, resumption.
void test_disconnect_recovery()
{
    Harness h;
    const auto id = h.order(1, d::Side::BUY, 100,
                            script_of({sig(1 * ms, T::ACK), fill(8 * ms, T::FULL_FILL, 100)}));
    check(id.has_value(), "disconnect recovery: order sent");
    if (!id) {
        return;
    }
    h.set_time(2 * ms);
    expect_accepted(h.step(), "disconnect recovery: ack");
    h.set_time(5 * ms);
    h.drop_connection();
    check(h.machine(*id).state() == S::RECONCILIATION_REQUIRED,
          "disconnect: non-terminal order to RECONCILIATION_REQUIRED");
    check(h.trading().reachable_state() == State::HALTED, "disconnect: HALTED");
    check(rejected_for_reconciliation(h.evaluate(10, d::Side::BUY, 10)),
          "disconnect: RMS blocks new intents");

    // While down: the venue cannot be queried; reconciliation is unavailable.
    h.set_time(12 * ms);
    const auto in_halted = h.reconcile();
    expect_outcome_error(in_halted, RE::EXTERNAL_UNAVAILABLE, "disconnect: unavailable while down");
    check(h.last_query_error() == E::VENUE_UNREACHABLE, "disconnect: query unreachable");
    check(h.trading().reachable_state() == State::HALTED, "disconnect: stays HALTED");
    (void)h.recover();
    check(h.trading().reachable_state() == State::RECONCILING, "disconnect: recovery requested");
    const auto unavailable = h.reconcile();
    expect_outcome_error(unavailable, RE::EXTERNAL_UNAVAILABLE,
                         "disconnect: unavailable in RECONCILING");
    check(h.last_trading_input() ==
                  d::TradingInput::signal(TrE::RECONCILIATION_UNAVAILABLE, h.clock().peek()) &&
              h.trading().reachable_state() == State::HALTED,
          "disconnect: RECONCILIATION_UNAVAILABLE -> HALTED");

    // Reconnect: the fill (due +8 ms) was lost; the venue view has it.
    h.set_time(20 * ms);
    expect_accepted(h.matcher().reconnect(), "disconnect: reconnect");
    check(h.matcher().events_lost() == 1u, "disconnect: one response lost");
    (void)h.recover();
    check(h.resolve() == 1u, "disconnect: one resolution");
    check(h.machine(*id).state() == S::FILLED, "disconnect: RECONCILIATION_RESOLVED to FILLED");
    const auto matched = h.reconcile();
    check(is_match(matched), "disconnect: MATCH after resolution, got " + describe(matched));
    check(h.trading().reachable_state() == State::RECONCILING,
          "disconnect: MATCH needs the enable");
    (void)h.enable(d::GlobalTradingState::PAPER);
    h.set_time(21 * ms);
    const auto resumed = h.order(11, d::Side::SELL, 10, script_of({sig(1 * ms, T::ACK)}));
    check(resumed.has_value() && h.port().submits() == 2u, "disconnect: resumption after enable");
}

// ---------------------------------------------------------------------------
// Source scans
// ---------------------------------------------------------------------------

constexpr std::array<std::string_view, 45> banned_tokens{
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

void scan_file(const std::filesystem::path& file)
{
    const std::string text = read_text(file);
    for (const std::string& token : banned_tokens_in(text)) {
        check(false, "banned token '" + token + "' in " + file.string());
    }
    // No execution request is issued or even handled here (INV-01, rule R2).
    for (const std::string_view token : {"ExecutionRequestIssuer", "ExecutionIssuanceKey",
                                         "::issue(", "ExecutionRequest", "ExecutionPort"}) {
        check(text.find(token) == std::string::npos,
              "no execution token '" + std::string{token} + "' in " + file.string());
    }
    // Includes: the standard library, trading_platform/domain, the SHA-256
    // header, and the engine's own header only.
    std::istringstream lines{text};
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("#include <trading_platform/", 0) == 0) {
            const bool allowed =
                line.rfind("#include <trading_platform/domain/", 0) == 0 ||
                line.rfind("#include <trading_platform/audit/sha256.hpp>", 0) == 0 ||
                line.rfind("#include <trading_platform/reconciliation/reconciliation_engine.hpp>",
                           0) == 0;
            check(allowed, "allowed include in " + file.string() + ": " + line);
        } else if (line.rfind("#include \"", 0) == 0) {
            check(false, "no quoted include in " + file.string() + ": " + line);
        }
    }
}

void test_source_scan(const std::filesystem::path& root)
{
    std::vector<std::filesystem::path> files;
    for (const auto& dir : {root / "include" / "trading_platform" / "reconciliation",
                            root / "src" / "reconciliation"}) {
        std::error_code ec;
        check(std::filesystem::is_directory(dir, ec), "directory exists: " + dir.string());
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (it->is_regular_file() && (ext == ".hpp" || ext == ".cpp")) {
                files.push_back(it->path());
            }
        }
        check(!ec, "directory scanned without error: " + dir.string());
    }
    check(files.size() == 2, "reconciliation header and source scanned");
    for (const auto& file : files) {
        scan_file(file);
    }

    // Positive controls: the scan finds file I/O, the wall clock, and the
    // issuance path where they exist.
    check(!banned_tokens_in(read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp"))
               .empty(),
          "scan detects file I/O in the file adapter (positive control)");
    check(!banned_tokens_in(
               read_text(root / "include" / "trading_platform" / "adapters" / "system_clock.hpp"))
               .empty(),
          "scan detects the wall-clock adapter (positive control)");
    check(read_text(root / "src" / "rms" / "risk_engine.cpp").find("ExecutionRequest") !=
              std::string::npos,
          "scan detects request tokens in rms (positive control)");
    check(!banned_tokens_in("int x = rand();").empty() &&
              !banned_tokens_in("s = socket(AF_INET, 0, 0);").empty(),
          "scan detects randomness and sockets (positive control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: reconciliation_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_match_requires_human_enable();
    test_each_kind_halts();
    test_order_rules();
    test_view_validation();
    test_time_rules();
    test_engine_latching();
    test_trading_input_table();
    test_resolution();
    test_unresolved_count();
    test_encoding_and_determinism();
    test_sim_script_fates();
    test_sim_venue_view();
    test_sim_disconnect();
    test_sim_clock_and_latch();
    test_inv15_timeout();
    test_request_lost_stays_blocked();
    test_disconnect_recovery();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("reconciliation_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
