// Scenario tests for the scriptable mock execution adapter (TPLAT-031): the
// TPLAT-031 additions to the simulated matcher (cancel silence, adversarial
// delivery lags and redeliveries, scripted order queries, restart); every row
// of the order-state-machine.md section 2 transition table driven end to end
// through the real RMS, the matcher, and the order state machine; every
// unsolicited event (venue events, query answers, connection events) in
// every order state, against an oracle built from the parsed table; all 24
// OrderTransitionEvents and all 14 order states reached; the mandatory
// unknown-state policy (section 4.1, U1-U5) with the real RMS, trading state
// machine, and reconciliation engine; determinism; and source scans.
// Self-contained and offline; no external test framework.
//
// Usage: mock_adapter_test <repository root>
// The repository root is used only to read order-state-machine.md and to scan
// the matcher sources. Time comes only from a ManualClock; there are no
// threads and no network. All orders, scripts, configs, and views are
// synthetic and built in memory; the test writes no files. Checks are runtime
// code and are unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/adapters/simulated_matcher.hpp>
#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/memory_journal.hpp>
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
namespace r = trading_platform::rms;
namespace rc = trading_platform::reconciliation;

namespace {

using E = ex::ExecutionError;
using S = d::OrderState;
using State = d::ReachableTradingState;
using T = d::OrderEventType;
using TE = d::OrderTransitionEvent;
using TrE = d::TradingEvent;
using Outcome = d::TransitionOutcome;
using Code = d::RejectionCode;
using QF = ad::QueryFault;
using QS = ad::QueryStatus;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// New numeric values are fixed; nothing existing moved (D10).
static_assert(static_cast<int>(ad::CancelFate::DELIVERED) == 0);
static_assert(static_cast<int>(ad::CancelFate::RESPONSES_LOST) == 1);
static_assert(static_cast<int>(QF::NONE) == 0);
static_assert(static_cast<int>(QF::NOT_FOUND) == 1);
static_assert(static_cast<int>(QF::UNAVAILABLE) == 2);
static_assert(static_cast<int>(QF::STALE) == 3);
static_assert(static_cast<int>(QS::FOUND) == 0);
static_assert(static_cast<int>(QS::NOT_FOUND) == 1);
static_assert(static_cast<int>(QS::UNAVAILABLE) == 2);
static_assert(static_cast<int>(ad::SubmitFate::DELIVERED) == 0);
static_assert(static_cast<int>(ad::SubmitFate::RESPONSES_LOST) == 1);
static_assert(static_cast<int>(ad::SubmitFate::REQUEST_LOST) == 2);
static_assert(ex::execution_error_count == 17);
static_assert(static_cast<int>(E::VENUE_UNREACHABLE) == 16);
static_assert(ad::order_event_encoding_version == 1);
static_assert(d::all_order_transition_events.size() == 25);
static_assert(d::all_order_states.size() == 14);

// Failures are values.
static_assert(noexcept(std::declval<ad::SimulatedMatcher&>().query_order(d::OrderId{1})));
static_assert(noexcept(std::declval<ad::SimulatedMatcher&>().restart()));

// A scripted event is strict unless changed.
static_assert(ad::ScriptedEvent::signal(d::Duration{1}, T::ACK).delivery_lag == d::Duration{0});
static_assert(!ad::ScriptedEvent::signal(d::Duration{1}, T::ACK).redeliver_after.has_value());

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

std::string name(S s) { return std::string{d::to_string(s)}; }
std::string name(TE e) { return std::string{d::to_string(e)}; }

// ---------------------------------------------------------------------------
// Fixtures (synthetic data only; no real limits, accounts, or venues)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_time = 1'700'000'000'000'000'000;
constexpr std::int64_t sec = 1'000'000'000;
constexpr std::int64_t ms = 1'000'000;
constexpr std::int64_t hour = 3'600 * sec;
constexpr std::int64_t price_units = 1'000'000;  // 100.0000
constexpr std::int64_t order_qty = 10;

// Orchestration policy of the test driver (the adapter decides no timeout).
constexpr std::int64_t send_timeout = 20 * ms;
constexpr std::int64_t cancel_timeout = 20 * ms;
constexpr std::int64_t not_found_window = 20 * ms;
constexpr std::int64_t max_answer_age = 5 * ms;

constexpr d::ProducerId platform_source{501};
constexpr d::ProducerId venue_source{502};
constexpr d::OperatorId operator_id{31};
constexpr d::InstrumentId inst_a{101};
constexpr d::InstrumentId inst_b{102};
constexpr d::InstrumentId inst_unlisted{999};  // Not in the risk config.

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
    c.version = d::ConfigVersion::create("RISK-MOCK-1");
    c.schema_version = r::risk_config_schema_version;
    c.mode = State::PAPER;
    c.effective_from = d::Timestamp{base_time - 3'600 * sec};
    c.change_record_id = r::ChangeRecordId::create("CR-MOCK-1");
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

ad::OrderScript adversarial(ad::OrderScript script)
{
    script.adversarial = true;
    return script;
}

d::OrderTerms terms_of(d::InstrumentId instrument, d::Side side, std::int64_t quantity)
{
    return d::OrderTerms::create(instrument, d::StrategyId{5}, side, d::Quantity{quantity},
                                 d::OrderType::LIMIT, px(price_units), d::TimeInForce::DAY)
        .value();
}

// The order state machine input for a venue event (orchestration mapping, as
// in sim_matcher_test and reconciliation_test).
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

d::PositionSnapshot pos(d::InstrumentId instrument, std::int64_t net, d::PositionSource source,
                        d::Timestamp as_of)
{
    return d::PositionSnapshot::create(header(3, as_of), instrument, source, d::Quantity{net}, 0u,
                                       no_money(), no_money(), as_of)
        .value();
}

bool is_match(const rc::ReconciliationOutcome& o)
{
    return o.has_value() && o.result().status() == d::ReconciliationStatus::MATCH;
}

bool rejected_for_reconciliation(const r::RiskEvaluationResult& res)
{
    return res.status == r::EvaluationStatus::REJECTED && !res.request.has_value() &&
           res.decision.has_value() && res.decision->primary_code().has_value() &&
           (*res.decision->primary_code() == Code::RMS_RECONCILIATION_REQUIRED ||
            std::find(res.decision->secondary_codes().begin(),
                      res.decision->secondary_codes().end(),
                      Code::RMS_RECONCILIATION_REQUIRED) != res.decision->secondary_codes().end());
}

// Counts every call through the port (sends and cancels are counted here).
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
// Driver: the RMS, the matcher, the order and trading state machines, and the
// reconciliation engine, wired as orchestration would wire them. Every order
// state machine input comes from one documented source:
//
//   RMS_REJECT, RMS_APPROVE      the real RiskEngine's decision
//   SEND_ACCEPTED                submit() accepted the request
//   APPROVAL_EXPIRED             submit() refused it with REQUEST_EXPIRED
//   SEND_BLOCKED                 the driver's stand-in for the kill-switch
//                                send gate's refusal (TPLAT-052): nothing is
//                                submitted. This test does not link
//                                kill_switch; kill_switch_test drives the real
//                                gate.
//   ACK ... CANCEL_REJECTED_FILLED, and SEND_OUTCOME_UNKNOWN from SEND_UNKNOWN
//                                a delivered venue event (to_input)
//   SEND_OUTCOME_UNKNOWN         also: no venue event within send_timeout
//   QUERY_*                      a query_order() answer (query_input)
//   CANCEL_APPROVED              the driver's own cancel decision
//   CANCEL_SENT                  request_cancel() accepted
//   CANCEL_TIMEOUT               no cancel answer within cancel_timeout
//   DISCONNECT, RESTART          disconnect() / restart() accepted, to every
//                                non-terminal order
//   RECONCILIATION_RESOLVED      a reconciliation plan from query_venue()
//
// Orchestration's fail-closed rule (U1, U5): while PAPER or SHADOW, an invalid
// or late-fill transition triggers INVALID_ORDER_TRANSITION, and an order
// entering SUBMITTED_UNKNOWN or RECONCILIATION_REQUIRED triggers
// ORDER_STATE_UNKNOWN. With `dedupe`, a venue event already applied (same
// producer and event ID) is dropped (order-state-machine.md section 3).
// ---------------------------------------------------------------------------

struct Tracked {
    d::OrderStateMachine machine;
    std::optional<d::ExecutionRequest> request;
    d::Timestamp created_at;
    std::optional<d::Timestamp> sent_at;
    std::optional<d::Timestamp> cancel_sent_at;
    bool heard = false;
    bool cancel_answered = false;
};

class Driver {
  public:
    explicit Driver(bool dedupe = true)
        : clock_{at(0)},
          rms_{journal_, clock_, risk_config(), record_of(risk_config()), rms_identity},
          matcher_{ad::SimulatedMatcher::create(clock_, sim_identity)},
          recon_{rc::ReconciliationEngine::create(clock_, recon_identity, recon_policy)},
          trading_{d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0))},
          dedupe_{dedupe}
    {
        check(!rms_.config_error().has_value(), "driver: RMS config accepted");
        check(matcher_.has_value(), "driver: matcher created");
        check(recon_.has_value(), "driver: reconciliation engine created");
        port_.wrap(*matcher_);
        bring_up();
    }
    Driver(const Driver&) = delete;
    Driver& operator=(const Driver&) = delete;

    d::ManualClock& clock() { return clock_; }
    ad::SimulatedMatcher& matcher() { return *matcher_; }
    CountingPort& port() { return port_; }
    const d::TradingStateMachine& trading() const { return trading_; }
    const d::OrderStateMachine& machine(std::uint64_t id) const { return orders_.at(id).machine; }
    bool tracks(std::uint64_t id) const { return orders_.contains(id); }
    const std::vector<d::OrderEvent>& delivered() const { return delivered_; }
    const std::vector<d::OrderTransition>& transitions() const { return transitions_; }
    std::uint64_t duplicates_dropped() const { return duplicates_dropped_; }
    std::uint64_t block_activations() const { return block_activations_; }
    const std::vector<d::FailClosedCause>& triggers() const { return triggers_; }

    void set_time(std::int64_t offset) { clock_.set_time(at(offset)); }
    d::Timestamp now() const { return clock_.peek(); }

    // BOOT through RECONCILING, MATCH on empty views, and the human enable.
    void bring_up()
    {
        (void)trading_.apply(d::TradingInput::signal(TrE::CONFIG_LOADED, now()));
        (void)trading_.apply(d::TradingInput::signal(TrE::SELF_TESTS_PASSED, now()));
        (void)trading_.apply(d::TradingInput::signal(TrE::WARMUP_COMPLETE, now()));
        check(is_match(reconcile()), "driver: bring-up MATCH");
        (void)enable(d::GlobalTradingState::PAPER);
        check(trading_.reachable_state() == State::PAPER, "driver: bring-up to PAPER");
    }

    d::TradingTransition enable(d::GlobalTradingState mode)
    {
        return trading_.apply(
            d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id, mode, now()));
    }

    d::TradingTransition recover()
    {
        return trading_.apply(d::TradingInput::recovery(operator_id, true, now()));
    }

    // Unresolved orders (U1): SUBMITTED_UNKNOWN or RECONCILIATION_REQUIRED.
    std::uint32_t unresolved() const
    {
        std::uint32_t n = 0;
        for (const auto& [id, o] : orders_) {
            n += rc::is_unresolved(o.machine.state()) ? 1u : 0u;
        }
        return n;
    }

    // One RMS evaluation of a new intent, with inputs derived from the
    // tracked orders (orders still in INTENT_RECEIVED are not orders yet).
    r::RiskEvaluationResult evaluate(std::uint64_t intent, const d::OrderTerms& terms)
    {
        const d::Timestamp t = now();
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
        for (const auto& [id, o] : orders_) {
            const S s = o.machine.state();
            if (d::is_terminal(s) || s == S::INTENT_RECEIVED) {
                continue;
            }
            ++open;
            live.push_back(d::OrderId{id});
            if (o.machine.terms().instrument() == instrument) {
                (o.machine.terms().side() == d::Side::BUY ? working_buy : working_sell) +=
                    o.machine.remaining_quantity().value();
            }
        }
        const r::RiskInputs inputs{
            .intent = order_intent,
            .market = market,
            .position = position,
            .working_buy_quantity = d::Quantity{working_buy},
            .working_sell_quantity = d::Quantity{working_sell},
            .open_order_count = open,
            .unresolved_order_count = unresolved(),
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

    // A probe intent that is evaluated but not tracked (U1/U2 checks).
    r::RiskEvaluationResult probe(d::InstrumentId instrument, d::Side side, std::int64_t qty)
    {
        return evaluate(next_intent_++, terms_of(instrument, side, qty));
    }

    // A tracked order in INTENT_RECEIVED with the client order ID the RMS will
    // issue next, and its script registered under that ID.
    std::uint64_t intent_only(ad::OrderScript script, d::InstrumentId instrument = inst_a,
                              d::Side side = d::Side::BUY, std::int64_t qty = order_qty)
    {
        const std::uint64_t id = next_client_;
        check(!orders_.contains(id), "driver: client order ID " + std::to_string(id) + " is new");
        orders_.emplace(id, Tracked{d::OrderStateMachine::create(
                                        d::OrderId{id}, terms_of(instrument, side, qty), now())
                                        .value(),
                                    std::nullopt, now(), std::nullopt, std::nullopt});
        expect_accepted(matcher_->script_order(d::OrderId{id}, std::move(script)),
                        "driver: script for order " + std::to_string(id));
        return id;
    }

    // RMS_APPROVE or RMS_REJECT from the real RiskEngine's decision.
    TE evaluate_intent(std::uint64_t id)
    {
        Tracked& o = orders_.at(id);
        const auto res = evaluate(next_intent_++, o.machine.terms());
        if (res.status == r::EvaluationStatus::APPROVED && res.request) {
            check(res.request->client_order_id().value() == id,
                  "driver: RMS issues the predicted client order ID");
            ++next_client_;
            o.request.emplace(*res.request);
            (void)apply(id, d::OrderInput::signal(TE::RMS_APPROVE, now()));
            return TE::RMS_APPROVE;
        }
        (void)apply(id, d::OrderInput::signal(TE::RMS_REJECT, now()));
        return TE::RMS_REJECT;
    }

    // INTENT_RECEIVED then RMS_APPROVE; the order must be approved.
    std::uint64_t approve(ad::OrderScript script, d::InstrumentId instrument = inst_a,
                          d::Side side = d::Side::BUY, std::int64_t qty = order_qty)
    {
        const std::uint64_t id = intent_only(std::move(script), instrument, side, qty);
        check(evaluate_intent(id) == TE::RMS_APPROVE, "driver: order approved");
        return id;
    }

    // The send: SEND_ACCEPTED, or APPROVAL_EXPIRED on REQUEST_EXPIRED.
    std::optional<E> send(std::uint64_t id)
    {
        Tracked& o = orders_.at(id);
        if (!o.request) {
            check(false, "driver: send without a request");
            return E::UNKNOWN_ORDER;
        }
        const auto error = port_.submit(*o.request);
        if (!error) {
            o.sent_at = now();
            (void)apply(id, d::OrderInput::signal(TE::SEND_ACCEPTED, now()));
        } else if (*error == E::REQUEST_EXPIRED) {
            (void)apply(id, d::OrderInput::signal(TE::APPROVAL_EXPIRED, now()));
        }
        return error;
    }

    // The kill-switch send gate refused the request (stand-in, see above):
    // nothing reaches the port, and the order takes SEND_BLOCKED.
    void block_send(std::uint64_t id)
    {
        const Tracked& o = orders_.at(id);
        check(o.request.has_value(), "driver: block without a request");
        const std::uint64_t sends = port_.submits();
        (void)apply(id, d::OrderInput::signal(TE::SEND_BLOCKED, now()));
        check(port_.submits() == sends, "driver: a blocked send submits nothing");
    }

    // approve() then send(); the send must be accepted.
    std::uint64_t place(ad::OrderScript script, d::InstrumentId instrument = inst_a,
                        d::Side side = d::Side::BUY, std::int64_t qty = order_qty)
    {
        const std::uint64_t id = approve(std::move(script), instrument, side, qty);
        expect_accepted(send(id), "driver: send of order " + std::to_string(id));
        return id;
    }

    // Delivers due venue events and applies them.
    std::optional<E> step()
    {
        const ex::EventBatch batch = port_.advance_to(now());
        if (!batch.has_value()) {
            return batch.error();
        }
        for (const d::OrderEvent& e : batch.events()) {
            delivered_.push_back(e);
            const std::pair<std::uint64_t, std::uint64_t> key{e.header().producer().value(),
                                                              e.header().id().value()};
            if (dedupe_ && !seen_.insert(key).second) {
                ++duplicates_dropped_;
                continue;
            }
            const std::uint64_t id = e.client_order_id().value();
            const auto found = orders_.find(id);
            if (found == orders_.end()) {
                continue;
            }
            found->second.heard = true;
            if (e.type() == T::CANCEL_CONFIRMED || e.type() == T::CANCEL_REJECTED) {
                found->second.cancel_answered = true;
            }
            (void)apply(id, to_input(e));
        }
        return std::nullopt;
    }

    // Orchestration's timers over the adapter's silence.
    void poll_timeouts()
    {
        const auto elapsed = [&](const std::optional<d::Timestamp>& since, std::int64_t window) {
            const auto waited = since ? now().checked_since(*since) : std::nullopt;
            return waited.has_value() && !(*waited < d::Duration{window});
        };
        std::vector<std::pair<std::uint64_t, TE>> due;
        for (const auto& [id, o] : orders_) {
            const S s = o.machine.state();
            if (s == S::SUBMISSION_PENDING && !o.heard && elapsed(o.sent_at, send_timeout)) {
                due.emplace_back(id, TE::SEND_OUTCOME_UNKNOWN);
            } else if (s == S::CANCEL_PENDING && !o.cancel_answered &&
                       elapsed(o.cancel_sent_at, cancel_timeout)) {
                due.emplace_back(id, TE::CANCEL_TIMEOUT);
            }
        }
        for (const auto& [id, event] : due) {
            (void)apply(id, d::OrderInput::signal(event, now()));
        }
    }

    // The order state machine input for a query answer, or nullopt if none
    // applies yet: UNAVAILABLE and answers older than max_answer_age are
    // QUERY_UNAVAILABLE; FOUND maps the venue state (CANCELLED and EXPIRED
    // have no query event); NOT_FOUND counts only after not_found_window.
    std::optional<d::OrderInput> query_input(std::uint64_t id, const ad::OrderQueryAnswer& answer)
    {
        const Tracked& o = orders_.at(id);
        const auto plain = [&](TE e) { return d::OrderInput::signal(e, now()); };
        if (answer.status == QS::UNAVAILABLE) {
            return plain(TE::QUERY_UNAVAILABLE);
        }
        const auto age = now().checked_since(answer.as_of);
        if (!age || d::Duration{max_answer_age} < *age) {
            return plain(TE::QUERY_UNAVAILABLE);
        }
        if (answer.status == QS::NOT_FOUND) {
            const d::Timestamp from = o.sent_at ? *o.sent_at : o.created_at;
            const auto waited = now().checked_since(from);
            if (waited && !(*waited < d::Duration{not_found_window})) {
                return plain(TE::QUERY_NOT_FOUND);
            }
            return std::nullopt;
        }
        if (!answer.order) {
            return std::nullopt;
        }
        const d::Quantity filled = answer.order->filled;
        switch (answer.order->state) {
        case S::ACKNOWLEDGED:
            return d::OrderInput::query_result(TE::QUERY_FOUND_WORKING, filled, now());
        case S::PARTIALLY_FILLED:
            return d::OrderInput::query_result(TE::QUERY_FOUND_PARTIALLY_FILLED, filled, now());
        case S::FILLED:
            return d::OrderInput::query_result(TE::QUERY_FOUND_FILLED, filled, now());
        case S::REJECTED:
            return d::OrderInput::query_result(TE::QUERY_FOUND_REJECTED, filled, now());
        default:
            return std::nullopt;
        }
    }

    // One query_order() call and its input, applied; nullopt if none.
    std::optional<d::OrderInput> query(std::uint64_t id)
    {
        auto answer = matcher_->query_order(d::OrderId{id});
        if (const E* error = std::get_if<E>(&answer)) {
            last_query_error_ = *error;
            return std::nullopt;
        }
        last_query_error_.reset();
        last_answer_ = std::get<ad::OrderQueryAnswer>(answer);
        const auto input = query_input(id, *last_answer_);
        if (input) {
            (void)apply(id, *input);
        }
        return input;
    }

    const std::optional<ad::OrderQueryAnswer>& last_answer() const { return last_answer_; }
    const std::optional<E>& last_query_error() const { return last_query_error_; }

    void approve_cancel(std::uint64_t id)
    {
        (void)apply(id, d::OrderInput::signal(TE::CANCEL_APPROVED, now()));
    }

    std::optional<E> send_cancel(std::uint64_t id)
    {
        const auto error = port_.request_cancel(d::OrderId{id});
        if (!error) {
            orders_.at(id).cancel_sent_at = now();
            (void)apply(id, d::OrderInput::signal(TE::CANCEL_SENT, now()));
        }
        return error;
    }

    // Connection events go to every non-terminal order; the trading state
    // fails closed.
    void disconnect()
    {
        expect_accepted(matcher_->disconnect(), "driver: disconnect");
        connection_event(TE::DISCONNECT, d::FailClosedCause::EXECUTION_DISCONNECT);
    }

    void reconnect() { expect_accepted(matcher_->reconnect(), "driver: reconnect"); }

    void restart()
    {
        expect_accepted(matcher_->restart(), "driver: restart");
        connection_event(TE::RESTART, d::FailClosedCause::ORDER_STATE_UNKNOWN);
    }

    d::Quantity net_position(d::InstrumentId instrument) const
    {
        std::int64_t net = 0;
        for (const auto& [id, o] : orders_) {
            if (o.machine.terms().instrument() == instrument) {
                net += o.machine.terms().side() == d::Side::BUY
                           ? o.machine.cumulative_filled().value()
                           : -o.machine.cumulative_filled().value();
            }
        }
        return d::Quantity{net};
    }

    rc::StateView internal() const
    {
        rc::StateView v{platform_source, now(), {}, {}};
        std::set<std::uint64_t> instruments;
        for (const auto& [id, o] : orders_) {
            v.orders.push_back(rc::OrderRecord{
                d::OrderId{id}, o.machine.terms().instrument(), o.machine.terms().side(),
                o.machine.ordered_quantity(), o.machine.state(), o.machine.cumulative_filled()});
            instruments.insert(o.machine.terms().instrument().value());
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

    rc::ReconciliationOutcome reconcile()
    {
        rc::ReconciliationOutcome outcome = recon_->reconcile(internal(), external());
        const auto input = rc::trading_input_for(outcome, trading_.reachable_state(), now());
        if (input) {
            (void)trading_.apply(*input);
        }
        return outcome;
    }

    // RECONCILIATION_RESOLVED (and query events) planned from the venue view.
    std::size_t resolve()
    {
        const auto out = external();
        if (!out) {
            return 0;
        }
        const auto plan = rc::plan_resolutions(internal(), *out, now());
        for (const rc::OrderResolution& p : plan) {
            (void)apply(p.client_order_id.value(), p.input);
        }
        return plan.size();
    }

    d::OrderTransition apply(std::uint64_t id, const d::OrderInput& input)
    {
        const std::uint32_t before = unresolved();
        const d::OrderTransition t = orders_.at(id).machine.apply(input);
        transitions_.push_back(t);
        if (before == 0u && unresolved() > 0u) {
            ++block_activations_;
        }
        const State ts = trading_.reachable_state();
        if (ts == State::PAPER || ts == State::SHADOW) {
            if (t.outcome != Outcome::APPLIED) {
                fail_closed(d::FailClosedCause::INVALID_ORDER_TRANSITION);
            } else if (rc::is_unresolved(t.to) && !rc::is_unresolved(t.from)) {
                fail_closed(d::FailClosedCause::ORDER_STATE_UNKNOWN);
            }
        }
        return t;
    }

  private:
    void fail_closed(d::FailClosedCause cause)
    {
        triggers_.push_back(cause);
        (void)trading_.apply(d::TradingInput::trigger(cause, now()));
    }

    void connection_event(TE event, d::FailClosedCause cause)
    {
        const State ts = trading_.reachable_state();
        for (auto& [id, o] : orders_) {
            if (!d::is_terminal(o.machine.state())) {
                (void)apply(id, d::OrderInput::signal(event, now()));
            }
        }
        if (trading_.reachable_state() == ts && (ts == State::PAPER || ts == State::SHADOW)) {
            fail_closed(cause);
        }
    }

    a::MemoryJournal journal_;
    d::ManualClock clock_;
    r::RiskEngine rms_;
    std::optional<ad::SimulatedMatcher> matcher_;
    CountingPort port_;
    std::optional<rc::ReconciliationEngine> recon_;
    d::TradingStateMachine trading_;
    bool dedupe_;
    std::map<std::uint64_t, Tracked> orders_;
    std::vector<d::OrderEvent> delivered_;
    std::vector<d::OrderTransition> transitions_;
    std::set<std::pair<std::uint64_t, std::uint64_t>> seen_;
    std::uint64_t duplicates_dropped_ = 0;
    std::uint64_t block_activations_ = 0;
    std::vector<d::FailClosedCause> triggers_;
    std::optional<ad::OrderQueryAnswer> last_answer_;
    std::optional<E> last_query_error_;
    std::uint64_t next_intent_ = 1;
    std::uint64_t next_client_ = rms_identity.first_client_order_id.value();
};

// A standalone matcher on its own clock, for adapter-level checks.
struct MatcherEnv {
    d::ManualClock clock{at(0)};
    std::optional<ad::SimulatedMatcher> matcher = ad::SimulatedMatcher::create(clock, sim_identity);
    a::MemoryJournal journal;
    r::RiskEngine rms{journal, clock, risk_config(), record_of(risk_config()), rms_identity};
    std::uint64_t next_intent = 1;

    void set_time(std::int64_t offset) { clock.set_time(at(offset)); }

    // A request issued by the real RMS (orders are issued only there).
    d::ExecutionRequest request(d::Side side = d::Side::BUY, std::int64_t qty = order_qty,
                                d::InstrumentId instrument = inst_a)
    {
        const d::Timestamp t = clock.peek();
        const std::uint64_t intent = next_intent++;
        const auto terms = terms_of(instrument, side, qty);
        const auto order_intent =
            d::OrderIntent::create(header(intent * 10 + 1, t), d::IntentId{intent}, terms).value();
        const auto market =
            d::MarketState::create(header(intent * 10 + 2, t), instrument, px(price_units), t,
                                   d::Duration{0}, d::MarketValidity{true, true, true})
                .value();
        const auto position =
            d::PositionSnapshot::create(header(intent * 10 + 3, t), instrument,
                                        d::PositionSource::INTERNAL, d::Quantity{0}, 0u, no_money(),
                                        no_money(), t)
                .value();
        const r::RiskInputs inputs{
            .intent = order_intent,
            .market = market,
            .position = position,
            .working_buy_quantity = d::Quantity{0},
            .working_sell_quantity = d::Quantity{0},
            .open_order_count = 0u,
            .unresolved_order_count = 0u,
            .live_client_order_ids = {},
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
        const auto res = rms.evaluate_order(inputs, State::PAPER);
        check(res.status == r::EvaluationStatus::APPROVED && res.request.has_value(),
              "matcher env: request approved");
        return *res.request;
    }

    std::vector<d::OrderEvent> step_events(std::string_view what)
    {
        const ex::EventBatch batch = matcher->step();
        check(batch.has_value(), std::string{what} + ": step succeeds");
        return batch.has_value() ? batch.events() : std::vector<d::OrderEvent>{};
    }
};

std::optional<ad::OrderQueryAnswer> answer_of(std::variant<ad::OrderQueryAnswer, E> v)
{
    if (const auto* ans = std::get_if<ad::OrderQueryAnswer>(&v)) {
        return *ans;
    }
    return std::nullopt;
}

std::optional<E> error_of(const std::variant<ad::OrderQueryAnswer, E>& v)
{
    if (const E* e = std::get_if<E>(&v)) {
        return *e;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Script validation (TPLAT-031 rules)
// ---------------------------------------------------------------------------

void test_script_validation()
{
    MatcherEnv env;
    auto& m = *env.matcher;
    std::uint64_t next = 1;
    const auto expect_malformed = [&](ad::OrderScript script, std::string_view what) {
        const d::OrderId id{next++};
        expect_error(m.script_order(id, script), E::SCRIPT_MALFORMED, what);
        // A refused script registers nothing: the same ID takes a valid one.
        expect_accepted(m.script_order(id, script_of({sig(1 * ms, T::ACK)})),
                        std::string{what} + ": ID still free");
    };
    const auto expect_ok = [&](ad::OrderScript script, std::string_view what) {
        expect_accepted(m.script_order(d::OrderId{next++}, std::move(script)), what);
    };

    // Strict scripts: no lag, no redelivery, no CANCEL_REJECTED in on_submit.
    expect_malformed(script_of({sig(1 * ms, T::ACK).lagged(d::Duration{ms})}),
                     "strict: delivery lag");
    expect_malformed(script_of({sig(1 * ms, T::ACK).redelivered(d::Duration{ms})}),
                     "strict: redelivery");
    expect_malformed(script_of({sig(1 * ms, T::CANCEL_REJECTED)}),
                     "strict: CANCEL_REJECTED in on_submit");
    expect_malformed(script_of({sig(1 * ms, T::ACK)},
                               std::vector<ad::ScriptedEvent>{
                                   sig(1 * ms, T::CANCEL_CONFIRMED).lagged(d::Duration{ms})}),
                     "strict: lag in on_cancel");

    // Adversarial scripts: the same are allowed, within bounds.
    expect_ok(adversarial(script_of({sig(1 * ms, T::ACK).lagged(d::Duration{ms})})),
              "adversarial: delivery lag");
    expect_ok(adversarial(script_of({sig(1 * ms, T::ACK).lagged(d::Duration{0})})),
              "adversarial: zero lag");
    expect_ok(adversarial(script_of({sig(1 * ms, T::ACK).redelivered(d::Duration{1})})),
              "adversarial: redelivery");
    expect_ok(adversarial(script_of({sig(1 * ms, T::CANCEL_REJECTED)})),
              "adversarial: unsolicited CANCEL_REJECTED");
    expect_malformed(adversarial(script_of({sig(1 * ms, T::ACK).lagged(d::Duration{-1})})),
                     "adversarial: negative lag");
    expect_malformed(adversarial(script_of({sig(1 * ms, T::ACK).redelivered(d::Duration{0})})),
                     "adversarial: zero redelivery");
    expect_malformed(adversarial(script_of({sig(1 * ms, T::ACK).redelivered(d::Duration{-5})})),
                     "adversarial: negative redelivery");
    // Delays still never decrease, and fill fields still match the kind.
    expect_malformed(adversarial(script_of({sig(2 * ms, T::ACK), sig(1 * ms, T::EXPIRY)})),
                     "adversarial: decreasing delay");
    expect_malformed(adversarial(script_of({ad::ScriptedEvent{d::Duration{ms}, T::FULL_FILL,
                                                              d::Quantity{0}, std::nullopt}})),
                     "adversarial: fill without fields");
    expect_malformed(adversarial(script_of({sig(1 * ms, T::ACK)},
                                           std::vector<ad::ScriptedEvent>{sig(1 * ms, T::EXPIRY)})),
                     "adversarial: EXPIRY in on_cancel");

    // Cancel fate.
    {
        auto s = script_of({sig(1 * ms, T::ACK)});
        s.cancel_fate = ad::CancelFate::RESPONSES_LOST;
        expect_malformed(s, "cancel RESPONSES_LOST without on_cancel");
        s.on_cancel = std::vector<ad::ScriptedEvent>{};
        expect_ok(s, "cancel RESPONSES_LOST with an empty on_cancel");
        s.cancel_fate = static_cast<ad::CancelFate>(7);
        expect_malformed(s, "unknown cancel fate");
    }
    // Query faults.
    {
        auto s = script_of({sig(1 * ms, T::ACK)});
        s.on_query = {ad::ScriptedQuery::of(QF::NOT_FOUND), ad::ScriptedQuery::of(QF::UNAVAILABLE),
                      ad::ScriptedQuery::stale(d::Duration{ms}), ad::ScriptedQuery::of(QF::NONE)};
        expect_ok(s, "query faults of every kind");
        s.on_query = {ad::ScriptedQuery::stale(d::Duration{0})};
        expect_malformed(s, "STALE with zero age");
        s.on_query = {ad::ScriptedQuery{QF::UNAVAILABLE, d::Duration{ms}}};
        expect_malformed(s, "UNAVAILABLE with an age");
        s.on_query = {ad::ScriptedQuery{static_cast<QF>(9), d::Duration{0}}};
        expect_malformed(s, "unknown query fault");
    }

    // Fill checks stay fail-closed in adversarial scripts: overfill, a fill of
    // the wrong kind, and a price outside the limit are refused at submit,
    // lagged or not, and the refused submit accepts nothing.
    {
        MatcherEnv e1;
        const std::vector<std::pair<std::string_view, std::pair<ad::OrderScript, E>>> cases = {
            {"adversarial overfill",
             {adversarial(script_of({fill(1 * ms, T::PARTIAL_FILL, 6),
                                     fill(2 * ms, T::FULL_FILL, 6).lagged(d::Duration{ms})})),
              E::FILL_EXCEEDS_QUANTITY}},
            {"adversarial full fill that does not complete",
             {adversarial(script_of({fill(1 * ms, T::FULL_FILL, 4).lagged(d::Duration{ms})})),
              E::FILL_TYPE_MISMATCH}},
            {"adversarial price above the buy limit",
             {adversarial(
                  script_of({ad::ScriptedEvent::fill(d::Duration{ms}, T::FULL_FILL,
                                                     d::Quantity{order_qty}, px(price_units + 1))
                                 .redelivered(d::Duration{ms})})),
              E::FILL_PRICE_INVALID}},
        };
        for (const auto& [what, c] : cases) {
            const auto req = e1.request();
            expect_accepted(e1.matcher->script_order(req.client_order_id(), c.first),
                            std::string{what} + ": script accepted");
            expect_error(e1.matcher->submit(req), c.second, std::string{what} + ": refused");
        }
        check(e1.matcher->events_pending() == 0u && !e1.matcher->failed(),
              "adversarial fill checks: nothing scheduled, not latched");
    }

    // Time overflow from a lag or redelivery is refused at submit, and the
    // refused submit accepts nothing.
    {
        MatcherEnv e2;
        const auto req = e2.request();
        const std::int64_t huge = std::numeric_limits<std::int64_t>::max() - base_time;
        expect_accepted(
            e2.matcher->script_order(
                req.client_order_id(),
                adversarial(script_of({sig(1 * ms, T::ACK).lagged(d::Duration{huge})}))),
            "overflow: script");
        expect_error(e2.matcher->submit(req), E::TIME_OVERFLOW, "overflow: lag at submit");
        check(e2.matcher->events_pending() == 0u && !e2.matcher->failed(),
              "overflow: nothing scheduled, not latched");
        const auto r2 = e2.request();
        expect_accepted(
            e2.matcher->script_order(
                r2.client_order_id(),
                adversarial(script_of(
                    {sig(1 * ms, T::ACK).lagged(d::Duration{ms}).redelivered(d::Duration{huge})}))),
            "overflow: redelivery script");
        expect_error(e2.matcher->submit(r2), E::TIME_OVERFLOW, "overflow: redelivery at submit");
    }
}

// ---------------------------------------------------------------------------
// Strict scripts are unchanged; the adversarial flag alone changes nothing
// ---------------------------------------------------------------------------

std::vector<d::OrderEvent> run_reference(bool adversarial_flag)
{
    MatcherEnv env;
    const auto req = env.request();
    auto script = script_of(
        {sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4), fill(5 * ms, T::FULL_FILL, 6)},
        std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_REJECTED)});
    script.adversarial = adversarial_flag;
    expect_accepted(env.matcher->script_order(req.client_order_id(), script), "reference: script");
    expect_accepted(env.matcher->submit(req), "reference: submit");
    std::vector<d::OrderEvent> all;
    env.set_time(3 * ms);
    for (const auto& e : env.step_events("reference")) {
        all.push_back(e);
    }
    expect_accepted(env.matcher->request_cancel(req.client_order_id()), "reference: cancel");
    env.set_time(10 * ms);
    for (const auto& e : env.step_events("reference")) {
        all.push_back(e);
    }
    check(env.matcher->digest() == ad::event_sequence_digest(all), "reference: digest");
    return all;
}

void test_strict_unchanged()
{
    const auto strict = run_reference(false);
    const auto flagged = run_reference(true);
    check(strict.size() == 4u, "strict: four events delivered");
    check(strict == flagged, "adversarial flag without lags or redeliveries changes nothing");
    for (const auto& e : strict) {
        check(e.header().produced_at() == e.event_time(), "strict: produced_at equals event time");
    }
}

// ---------------------------------------------------------------------------
// Cancel silence (CancelFate::RESPONSES_LOST) and the caller's cancel timeout
// ---------------------------------------------------------------------------

void test_cancel_responses_lost()
{
    Driver drv;
    drv.set_time(1 * sec);
    auto script = script_of({sig(1 * ms, T::ACK)},
                            std::vector<ad::ScriptedEvent>{sig(2 * ms, T::CANCEL_CONFIRMED)});
    script.cancel_fate = ad::CancelFate::RESPONSES_LOST;
    const auto id = drv.place(script);
    drv.set_time(1 * sec + 2 * ms);
    expect_accepted(drv.step(), "cancel lost: ack");
    check(drv.machine(id).state() == S::ACKNOWLEDGED, "cancel lost: ACKNOWLEDGED");
    drv.approve_cancel(id);
    expect_accepted(drv.send_cancel(id), "cancel lost: cancel sent");
    check(drv.machine(id).state() == S::CANCEL_PENDING, "cancel lost: CANCEL_PENDING");

    // The venue applies the confirmation; nothing reaches the caller.
    drv.set_time(1 * sec + 10 * ms);
    expect_accepted(drv.step(), "cancel lost: step");
    check(drv.delivered().size() == 1u, "cancel lost: only the ack was delivered");
    check(drv.matcher().events_pending() == 0u, "cancel lost: nothing pending");
    const auto venue = answer_of(drv.matcher().query_order(d::OrderId{id}));
    check(venue && venue->order && venue->order->state == S::CANCELLED,
          "cancel lost: the venue holds the order CANCELLED");

    // The adapter decides nothing: no timeout before the caller's window.
    drv.poll_timeouts();
    check(drv.machine(id).state() == S::CANCEL_PENDING, "cancel lost: still pending in window");
    drv.set_time(1 * sec + 2 * ms + cancel_timeout);
    drv.poll_timeouts();
    check(drv.machine(id).state() == S::RECONCILIATION_REQUIRED,
          "cancel lost: CANCEL_TIMEOUT -> RECONCILIATION_REQUIRED");
    check(drv.triggers() ==
              std::vector<d::FailClosedCause>{d::FailClosedCause::ORDER_STATE_UNKNOWN},
          "cancel lost: orchestration fails closed (ORDER_STATE_UNKNOWN)");

    // Settled from the venue's view.
    (void)drv.recover();
    check(drv.resolve() == 1u, "cancel lost: one resolution");
    check(drv.machine(id).state() == S::CANCELLED, "cancel lost: resolved to CANCELLED");
    check(is_match(drv.reconcile()), "cancel lost: MATCH after resolution");
}

// ---------------------------------------------------------------------------
// Adversarial delivery: lag (out-of-order arrival) and redelivery (duplicates)
// ---------------------------------------------------------------------------

void test_lagged_fill_after_cancel()
{
    // The venue fills 4 at +3 ms and confirms the cancel at +6 ms; the fill is
    // delivered at +20 ms, after the confirmation.
    Driver drv;
    drv.set_time(1 * sec);
    const auto id = drv.place(adversarial(script_of(
        {sig(1 * ms, T::ACK), fill(3 * ms, T::PARTIAL_FILL, 4).lagged(d::Duration{17 * ms})},
        std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_CONFIRMED)})));
    drv.set_time(1 * sec + 2 * ms);
    expect_accepted(drv.step(), "lag: ack");
    drv.set_time(1 * sec + 5 * ms);
    drv.approve_cancel(id);
    expect_accepted(drv.send_cancel(id), "lag: cancel");
    drv.set_time(1 * sec + 7 * ms);
    expect_accepted(drv.step(), "lag: cancel confirmation");
    check(drv.machine(id).state() == S::CANCELLED, "lag: CANCELLED first");

    const auto venue = answer_of(drv.matcher().query_order(d::OrderId{id}));
    check(venue && venue->order && venue->order->state == S::CANCELLED &&
              venue->order->filled == d::Quantity{4},
          "lag: the venue already holds the fill (CANCELLED, filled 4)");

    drv.set_time(1 * sec + 20 * ms);
    expect_accepted(drv.step(), "lag: late fill");
    check(drv.delivered().size() == 3u && drv.delivered().back().type() == T::PARTIAL_FILL &&
              drv.delivered().back().event_time() == at(1 * sec + 3 * ms) &&
              drv.delivered().back().header().produced_at() == at(1 * sec + 20 * ms),
          "lag: event time is the venue time, produced_at the delivery time");
    const auto& ts = drv.transitions();
    check(!ts.empty() && ts.back().from == S::CANCELLED &&
              ts.back().outcome == Outcome::LATE_FILL_ANOMALY &&
              ts.back().to == S::RECONCILIATION_REQUIRED &&
              ts.back().cumulative_filled == d::Quantity{4},
          "lag: LATE_FILL_ANOMALY, fill applied, RECONCILIATION_REQUIRED");
    check(!drv.triggers().empty() &&
              drv.triggers().back() == d::FailClosedCause::INVALID_ORDER_TRANSITION,
          "lag: orchestration fails closed (INVALID_ORDER_TRANSITION)");
    (void)drv.recover();
    check(drv.resolve() == 1u && drv.machine(id).state() == S::CANCELLED,
          "lag: resolved to CANCELLED with the fill");
    check(is_match(drv.reconcile()), "lag: MATCH (positions agree)");
}

void test_redelivery()
{
    // The partial fill is delivered twice: identical event ID, sequence, and
    // content; the venue counts it once.
    const auto run = [](bool dedupe) {
        Driver drv{dedupe};
        drv.set_time(1 * sec);
        const auto id = drv.place(adversarial(
            script_of({sig(1 * ms, T::ACK),
                       fill(2 * ms, T::PARTIAL_FILL, 4).redelivered(d::Duration{3 * ms})})));
        drv.set_time(1 * sec + 10 * ms);
        expect_accepted(drv.step(), "redelivery: step");
        std::pair<std::uint64_t, std::int64_t> out{id, drv.machine(id).cumulative_filled().value()};
        const auto& ev = drv.delivered();
        check(ev.size() == 3u && ev[1] == ev[2] && ev[1].type() == T::PARTIAL_FILL,
              "redelivery: the second copy is identical");
        check(ev.size() == 3u && ev[2].header().produced_at() == at(1 * sec + 2 * ms),
              "redelivery: the copy keeps the first produced_at");
        check(drv.matcher().digest() == ad::event_sequence_digest(ev),
              "redelivery: digest covers both deliveries");
        check(drv.matcher().events_returned() == 3u, "redelivery: three events returned");
        const auto venue = answer_of(drv.matcher().query_order(d::OrderId{id}));
        check(venue && venue->order && venue->order->filled == d::Quantity{4},
              "redelivery: the venue counts the fill once");
        if (dedupe) {
            check(drv.duplicates_dropped() == 1u, "redelivery: driver drops the duplicate");
        }
        return out;
    };
    // Without de-duplication the state machine double-counts (it has no event
    // identity): orchestration must de-duplicate (section 3).
    const auto raw = run(false);
    check(raw.second == 8, "redelivery: a forwarded duplicate double-counts (hazard shown)");
    const auto deduped = run(true);
    check(deduped.second == 4, "redelivery: de-duplicated by event ID, filled 4");

    // A redelivery whose first delivery was lost is lost too.
    MatcherEnv env;
    const auto req = env.request();
    expect_accepted(
        env.matcher->script_order(
            req.client_order_id(),
            adversarial(script_of({sig(1 * ms, T::ACK).redelivered(d::Duration{10 * ms})}))),
        "lost first: script");
    expect_accepted(env.matcher->submit(req), "lost first: submit");
    env.set_time(2 * ms);
    expect_accepted(env.matcher->disconnect(), "lost first: disconnect");
    env.set_time(3 * ms);
    expect_accepted(env.matcher->reconnect(), "lost first: reconnect");
    check(env.matcher->events_lost() == 1u, "lost first: ack lost");
    env.set_time(20 * ms);
    check(env.step_events("lost first").empty(), "lost first: no redelivery");
    check(env.matcher->events_lost() == 2u && env.matcher->events_pending() == 0u,
          "lost first: redelivery counted lost");
    check(env.matcher->events_returned() == 0u, "lost first: nothing returned");
}

// ---------------------------------------------------------------------------
// query_order()
// ---------------------------------------------------------------------------

void test_query_order()
{
    MatcherEnv env;
    auto& m = *env.matcher;
    const auto req = env.request();
    const d::OrderId id = req.client_order_id();

    expect_error(error_of(m.query_order(d::OrderId{0})), E::UNKNOWN_ORDER, "query: invalid ID");
    {
        const auto ans = answer_of(m.query_order(d::OrderId{424242}));
        check(ans && ans->status == QS::NOT_FOUND && !ans->order && ans->as_of == at(0),
              "query: an ID the venue never saw is NOT_FOUND");
    }

    auto script = script_of(
        {sig(1 * ms, T::ACK), fill(3 * ms, T::PARTIAL_FILL, 4), fill(6 * ms, T::FULL_FILL, 6)});
    script.on_query = {ad::ScriptedQuery::of(QF::UNAVAILABLE), ad::ScriptedQuery::of(QF::NOT_FOUND),
                       ad::ScriptedQuery::stale(d::Duration{4 * ms}),
                       ad::ScriptedQuery::of(QF::NONE)};
    expect_accepted(m.script_order(id, script), "query: script");
    // Faults apply before the submit too.
    {
        const auto ans = answer_of(m.query_order(id));
        check(ans && ans->status == QS::UNAVAILABLE && !ans->order, "query: fault 1 UNAVAILABLE");
    }
    env.set_time(1 * ms);
    expect_accepted(m.submit(req), "query: submit at +1 ms");

    // Unreachable: no fault used up.
    env.set_time(2 * ms);
    expect_accepted(m.disconnect(), "query: disconnect");
    expect_error(error_of(m.query_order(id)), E::VENUE_UNREACHABLE, "query: unreachable");
    expect_accepted(m.reconnect(), "query: reconnect");

    {
        const auto ans = answer_of(m.query_order(id));
        check(ans && ans->status == QS::NOT_FOUND && !ans->order,
              "query: fault 2 NOT_FOUND although the venue holds it");
    }
    env.set_time(5 * ms);
    {
        // STALE: as of +1 ms (the submit time): received, nothing applied yet.
        const auto ans = answer_of(m.query_order(id));
        check(ans && ans->status == QS::FOUND && ans->as_of == at(1 * ms) && ans->order &&
                  ans->order->state == S::ACKNOWLEDGED && ans->order->filled == d::Quantity{0},
              "query: fault 3 STALE shows the record as of 4 ms earlier");
    }
    {
        const auto ans = answer_of(m.query_order(id));
        check(ans && ans->status == QS::FOUND && ans->as_of == at(5 * ms) && ans->order &&
                  ans->order->state == S::PARTIALLY_FILLED && ans->order->filled == d::Quantity{4},
              "query: fault 4 NONE is the current record");
    }
    env.set_time(10 * ms);
    {
        const auto ans = answer_of(m.query_order(id));
        check(ans && ans->status == QS::FOUND && ans->order && ans->order->state == S::FILLED &&
                  ans->order->filled == d::Quantity{10} && ans->order->ordered == d::Quantity{10} &&
                  ans->order->instrument == inst_a && ans->order->side == d::Side::BUY,
              "query: faults used up, answers are the record");
        // FOUND matches the venue view at the same time.
        const auto view = m.query_venue();
        const auto* v = std::get_if<ad::VenueView>(&view);
        check(v && v->orders.size() == 1u && ans && ans->order && v->orders[0] == *ans->order,
              "query: FOUND equals query_venue()");
    }
    check(m.events_returned() == 0u, "query: queries deliver no events");

    // STALE before the venue received the order is NOT_FOUND.
    {
        MatcherEnv e2;
        const auto r2 = e2.request();
        auto s2 = script_of({sig(1 * ms, T::ACK)});
        s2.on_query = {ad::ScriptedQuery::stale(d::Duration{3 * ms})};
        expect_accepted(e2.matcher->script_order(r2.client_order_id(), s2), "stale: script");
        e2.set_time(10 * ms);
        expect_accepted(e2.matcher->submit(r2), "stale: submit at +10 ms");
        e2.set_time(12 * ms);
        const auto ans = answer_of(e2.matcher->query_order(r2.client_order_id()));
        check(ans && ans->status == QS::NOT_FOUND && ans->as_of == at(9 * ms),
              "stale: as of before the receipt, NOT_FOUND");
    }
    // REQUEST_LOST: the venue never had it.
    {
        MatcherEnv e3;
        const auto r3 = e3.request();
        expect_accepted(
            e3.matcher->script_order(r3.client_order_id(),
                                     script_of({}, std::nullopt, ad::SubmitFate::REQUEST_LOST)),
            "request lost: script");
        expect_accepted(e3.matcher->submit(r3), "request lost: submit");
        e3.set_time(5 * ms);
        const auto ans = answer_of(e3.matcher->query_order(r3.client_order_id()));
        check(ans && ans->status == QS::NOT_FOUND, "request lost: NOT_FOUND");
    }
    // STALE reaching before the earliest Timestamp: TIME_OVERFLOW, not used up.
    {
        d::ManualClock clock{d::Timestamp{std::numeric_limits<std::int64_t>::min() + 5}};
        auto m4 = ad::SimulatedMatcher::create(clock, sim_identity);
        auto s4 = script_of({});
        s4.on_query = {ad::ScriptedQuery::stale(d::Duration{10})};
        expect_accepted(m4->script_order(d::OrderId{7}, s4), "stale overflow: script");
        expect_error(error_of(m4->query_order(d::OrderId{7})), E::TIME_OVERFLOW,
                     "stale overflow: TIME_OVERFLOW");
        check(!m4->failed(), "stale overflow: not latched");
        expect_error(error_of(m4->query_order(d::OrderId{7})), E::TIME_OVERFLOW,
                     "stale overflow: the fault was not used up");
    }
    // Clock regression latches; every later query fails.
    {
        MatcherEnv e5;
        e5.set_time(5 * ms);
        check(answer_of(e5.matcher->query_order(d::OrderId{3})).has_value(), "latch: query");
        e5.set_time(4 * ms);
        expect_error(error_of(e5.matcher->query_order(d::OrderId{3})), E::CLOCK_REGRESSION,
                     "latch: regression");
        e5.set_time(6 * ms);
        expect_error(error_of(e5.matcher->query_order(d::OrderId{3})), E::ADAPTER_FAILED,
                     "latch: ADAPTER_FAILED after");
    }
}

// ---------------------------------------------------------------------------
// restart()
// ---------------------------------------------------------------------------

void test_restart()
{
    MatcherEnv env;
    auto& m = *env.matcher;
    const auto r1 = env.request();
    expect_accepted(m.script_order(r1.client_order_id(),
                                   script_of({sig(1 * ms, T::ACK), fill(5 * ms, T::PARTIAL_FILL, 4),
                                              fill(30 * ms, T::FULL_FILL, 6)})),
                    "restart: script 1");
    expect_accepted(m.submit(r1), "restart: submit 1");
    env.set_time(2 * ms);
    check(env.step_events("restart: ack").size() == 1u, "restart: ack delivered");
    const auto digest_before = m.digest();

    // Restart at +6 ms: the fill due at +5 ms (not yet collected) and the one
    // due at +30 ms are both lost.
    env.set_time(6 * ms);
    expect_accepted(m.restart(), "restart: accepted");
    check(m.events_pending() == 0u && m.events_lost() == 2u, "restart: both pending events lost");
    check(m.connected(), "restart: connected");
    check(m.digest() == digest_before, "restart: digest unchanged");

    // The venue keeps applying them on schedule.
    env.set_time(40 * ms);
    check(env.step_events("restart: after").empty(), "restart: nothing delivered later");
    const auto ans = answer_of(m.query_order(r1.client_order_id()));
    check(ans && ans->order && ans->order->state == S::FILLED &&
              ans->order->filled == d::Quantity{10},
          "restart: the venue filled the order anyway");

    // New actions are delivered as usual; numbering continues.
    const auto r2 = env.request();
    expect_accepted(m.script_order(r2.client_order_id(), script_of({sig(1 * ms, T::ACK)})),
                    "restart: script 2");
    expect_accepted(m.submit(r2), "restart: submit 2");
    env.set_time(41 * ms);
    const auto ev = env.step_events("restart: new order");
    check(ev.size() == 1u && ev[0].header().id() == d::ContractId{50'001} &&
              ev[0].header().sequence() == d::SequenceNumber{2},
          "restart: next event ID and sequence follow the earlier ones");

    // Restart while disconnected: allowed, and the connection is up after.
    expect_accepted(m.disconnect(), "restart: disconnect");
    expect_accepted(m.restart(), "restart: while down");
    check(m.connected(), "restart: reconnected");

    // Clock regression latches.
    env.set_time(40 * ms);
    expect_error(m.restart(), E::CLOCK_REGRESSION, "restart: regression");
    expect_error(m.restart(), E::ADAPTER_FAILED, "restart: latched");
}

// ---------------------------------------------------------------------------
// order-state-machine.md section 2, parsed
// ---------------------------------------------------------------------------

struct DocRow {
    std::string from;
    std::string event;
    std::string to;
};

std::string trim(std::string s)
{
    const auto first = s.find_first_not_of(' ');
    if (first == std::string::npos) {
        return {};
    }
    return s.substr(first, s.find_last_not_of(' ') - first + 1);
}

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::vector<DocRow> read_transition_rows(const std::string& text)
{
    std::vector<DocRow> rows;
    std::istringstream in{text};
    bool in_section = false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("## ", 0) == 0) {
            in_section = line == "## 2. Transition table";
            continue;
        }
        if (!in_section || line.rfind("| ", 0) != 0 || line.rfind("| From ", 0) == 0) {
            continue;
        }
        std::vector<std::string> cells;
        std::size_t start = 1;
        for (std::size_t bar = line.find('|', start); bar != std::string::npos;
             bar = line.find('|', start)) {
            cells.push_back(trim(line.substr(start, bar - start)));
            start = bar + 1;
        }
        if (cells.size() == 3) {
            rows.push_back(DocRow{cells[0], cells[1], cells[2]});
        } else {
            check(false, "transition row has three cells: " + line);
        }
    }
    return rows;
}

// Order-state names in a cell, in order of appearance.
std::vector<S> state_tokens(const std::string& cell)
{
    std::vector<S> out;
    std::string token;
    const auto flush = [&] {
        for (const S s : d::all_order_states) {
            if (token == d::to_string(s)) {
                out.push_back(s);
            }
        }
        token.clear();
    };
    for (const char c : cell) {
        if ((c >= 'A' && c <= 'Z') || c == '_') {
            token.push_back(c);
        } else {
            flush();
        }
    }
    flush();
    return out;
}

// Test-side reading of the Event column: the events each phrase names, in
// the order of the To column's alternatives.
std::optional<std::vector<TE>> events_of(const std::string& phrase)
{
    static const std::vector<std::pair<std::string_view, std::vector<TE>>> table = {
        {"RMS reject", {TE::RMS_REJECT}},
        {"RMS approve (journaled)", {TE::RMS_APPROVE}},
        {"Adapter accepts request for send", {TE::SEND_ACCEPTED}},
        {"Approval expired before send", {TE::APPROVAL_EXPIRED}},
        {"Send blocked by kill switch", {TE::SEND_BLOCKED}},
        {"Ack", {TE::ACK}},
        {"Reject", {TE::VENUE_REJECT}},
        {"Timeout / disconnect / send error", {TE::SEND_OUTCOME_UNKNOWN}},
        {"Fill before ack (partial / full)", {TE::PARTIAL_FILL, TE::FULL_FILL}},
        {"Authoritative query: found working", {TE::QUERY_FOUND_WORKING}},
        {"Authoritative query: found filled (partial / full)",
         {TE::QUERY_FOUND_PARTIALLY_FILLED, TE::QUERY_FOUND_FILLED}},
        {"Authoritative query: found rejected", {TE::QUERY_FOUND_REJECTED}},
        {"Authoritative query: not found after policy window", {TE::QUERY_NOT_FOUND}},
        {"Query unavailable", {TE::QUERY_UNAVAILABLE}},
        {"Partial fill", {TE::PARTIAL_FILL}},
        {"Full fill", {TE::FULL_FILL}},
        {"Unsolicited cancel / expiry", {TE::CANCEL_CONFIRMED, TE::EXPIRY}},
        {"Cancel approved", {TE::CANCEL_APPROVED}},
        {"Further partial fill", {TE::PARTIAL_FILL}},
        {"Final fill", {TE::FULL_FILL}},
        {"Expiry of remainder", {TE::EXPIRY}},
        {"Cancel sent", {TE::CANCEL_SENT}},
        {"Cancel confirmed", {TE::CANCEL_CONFIRMED}},
        {"Partial fill arrives (race)", {TE::PARTIAL_FILL}},
        {"Final fill arrives (race)", {TE::FULL_FILL}},
        {"Cancel rejected as already filled", {TE::CANCEL_REJECTED_FILLED}},
        {"Cancel timeout / disconnect", {TE::CANCEL_TIMEOUT, TE::DISCONNECT}},
        {"Disconnect or restart", {TE::DISCONNECT, TE::RESTART}},
        {"Reconciliation resolves to a definite state", {TE::RECONCILIATION_RESOLVED}},
    };
    for (const auto& [p, events] : table) {
        if (p == phrase) {
            return events;
        }
    }
    return std::nullopt;
}

// One documented transition: (from, event) -> immediate state.
// `then_filled`: the To cell says FILLED "(after fill confirmed)": the order
// waits in its state until the final fill. `that_state`: "That state".
struct Edge {
    S from;
    TE event;
    S to;
    bool then_filled;
    bool that_state;
    std::size_t row;
};

std::vector<S> non_terminal_states()
{
    std::vector<S> out;
    for (const S s : d::all_order_states) {
        if (!d::is_terminal(s)) {
            out.push_back(s);
        }
    }
    return out;
}

std::vector<Edge> parse_edges(const std::string& text)
{
    std::vector<Edge> edges;
    const auto rows = read_transition_rows(text);
    check(rows.size() == 29, "section 2 documents 29 rows");
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const DocRow& row = rows[i];
        const std::string label = "row " + std::to_string(i + 1) + " (" + row.event + ")";
        const auto events = events_of(row.event);
        check(events.has_value(), label + ": event phrase is known");
        if (!events) {
            continue;
        }
        const std::vector<S> from =
            row.from == "Any non-terminal" ? non_terminal_states() : state_tokens(row.from);
        check(!from.empty(), label + ": From names states");
        const bool that_state = row.to == "That state";
        const bool then_filled = row.to.find("(after fill confirmed)") != std::string::npos;
        const std::vector<S> to = state_tokens(row.to);
        check(that_state ? to.empty() : (to.size() == 1 || to.size() == events->size()),
              label + ": To names one state or one per event");
        for (std::size_t k = 0; k < events->size(); ++k) {
            for (const S f : from) {
                S target =
                    that_state ? S::RECONCILIATION_REQUIRED : (to.size() == 1 ? to[0] : to[k]);
                if (then_filled) {
                    target = f;  // Waits for the fill (section 2, "after fill confirmed").
                }
                edges.push_back(Edge{f, (*events)[k], target, then_filled, that_state, i + 1});
            }
        }
    }
    return edges;
}

struct Expected {
    Outcome outcome;
    S to;
};

// The parsed table, the late-fill rule under it, and invalid otherwise.
Expected oracle(const std::vector<Edge>& edges, S s, TE e)
{
    for (const Edge& edge : edges) {
        if (edge.from == s && edge.event == e && !edge.that_state) {
            return {Outcome::APPLIED, edge.to};
        }
    }
    const bool late_state = s == S::CANCELLED || s == S::EXPIRED || s == S::REJECTED;
    if (late_state && (e == TE::PARTIAL_FILL || e == TE::FULL_FILL)) {
        return {Outcome::LATE_FILL_ANOMALY, S::RECONCILIATION_REQUIRED};
    }
    return {Outcome::INVALID, S::RECONCILIATION_REQUIRED};
}

// ---------------------------------------------------------------------------
// Producing one (state, event) through the driver
// ---------------------------------------------------------------------------

enum class Producible {
    YES,
    NO_VENUE_ORDER,       // Before the send, the venue has no order to report on.
    TERMINAL_UNTOUCHED,   // Connection events go to non-terminal orders only.
    VENUE_CANNOT_REPORT,  // No venue history leads to this answer in this state.
    NOT_ATTEMPTED,        // A platform action outside its table rows.
};

std::string_view to_string(Producible p)
{
    switch (p) {
    case Producible::YES:
        return "YES";
    case Producible::NO_VENUE_ORDER:
        return "NO_VENUE_ORDER";
    case Producible::TERMINAL_UNTOUCHED:
        return "TERMINAL_UNTOUCHED";
    case Producible::VENUE_CANNOT_REPORT:
        return "VENUE_CANNOT_REPORT";
    case Producible::NOT_ATTEMPTED:
        return "NOT_ATTEMPTED";
    }
    return "INVALID";
}

struct Produced {
    Producible kind;
    std::optional<d::OrderTransition> transition;
    std::uint64_t id;
    std::vector<S> path;  // States the order passed through.
};

bool is_venue_event(TE e)
{
    switch (e) {
    case TE::ACK:
    case TE::VENUE_REJECT:
    case TE::SEND_OUTCOME_UNKNOWN:
    case TE::PARTIAL_FILL:
    case TE::FULL_FILL:
    case TE::CANCEL_CONFIRMED:
    case TE::EXPIRY:
    case TE::CANCEL_REJECTED_FILLED:
        return true;
    default:
        return false;
    }
}

bool is_query_event(TE e)
{
    switch (e) {
    case TE::QUERY_FOUND_WORKING:
    case TE::QUERY_FOUND_PARTIALLY_FILLED:
    case TE::QUERY_FOUND_FILLED:
    case TE::QUERY_FOUND_REJECTED:
    case TE::QUERY_NOT_FOUND:
    case TE::QUERY_UNAVAILABLE:
        return true;
    default:
        return false;
    }
}

bool is_found_query(TE e)
{
    return is_query_event(e) && e != TE::QUERY_NOT_FOUND && e != TE::QUERY_UNAVAILABLE;
}

// Venue events, query answers, and connection events: what can reach an order
// in any state without the platform choosing it.
bool is_unsolicited(TE e)
{
    return is_venue_event(e) || is_query_event(e) || e == TE::DISCONNECT || e == TE::RESTART;
}

bool pre_send(S s)
{
    return s == S::INTENT_RECEIVED || s == S::RMS_REJECTED || s == S::RISK_APPROVED;
}

// Times relative to the submit (T0 = 1 s).
constexpr std::int64_t t0 = 1 * sec;
constexpr std::int64_t t_cancel = 10 * ms;
constexpr std::int64_t t_query = 15 * ms;
constexpr std::int64_t t_event = 30 * ms;

// Drives one order to `s` through the driver, then produces `e` from its
// documented source. Prefixes (order of 10, buy LIMIT; times after T0):
//
//   INTENT_RECEIVED          tracked, not evaluated
//   RMS_REJECTED             evaluated for an unlisted instrument
//   RISK_APPROVED            approved, not sent
//   SUBMISSION_PENDING       sent, no response
//   SUBMITTED_UNKNOWN        SEND_UNKNOWN at +1 ms
//   ACKNOWLEDGED             ACK at +1 ms
//   PARTIALLY_FILLED         ACK, PARTIAL_FILL 4 at +2 ms
//   FILLED                   ACK, PARTIAL_FILL 4, FULL_FILL 6 at +3 ms
//   REJECTED                 REJECT at +1 ms
//   EXPIRED                  ACK, EXPIRY at +2 ms
//   CANCEL_REQUESTED         ACK; cancel approved at +10 ms
//   CANCEL_PENDING           ACK; cancel approved and sent at +10 ms
//   CANCELLED                ACK; cancel sent at +10 ms, confirmed at +11 ms
//   RECONCILIATION_REQUIRED  SEND_UNKNOWN; query UNAVAILABLE at +15 ms
//
// The event comes at +30 ms: a venue event appended to the script (in
// on_cancel if a cancel was sent and it answers one; a fill on a FILLED order
// is a redelivery of the prefix fill), a query answer (faults appended to the
// script; FOUND states set at +25 ms by events lagged an hour, so the venue
// holds them but has not delivered them), or a connection event.
Produced produce(S s, TE e)
{
    Driver drv{false};  // Forward duplicates: what the state machine does with them.
    drv.set_time(t0);
    const bool cancel_sent = s == S::CANCEL_PENDING || s == S::CANCELLED;
    const bool cancel_approved = cancel_sent || s == S::CANCEL_REQUESTED;
    const std::int64_t filled = s == S::PARTIALLY_FILLED ? 4 : (s == S::FILLED ? order_qty : 0);

    ad::OrderScript sc;
    sc.adversarial = true;
    auto& sub = sc.on_submit;
    switch (s) {
    case S::SUBMITTED_UNKNOWN:
    case S::RECONCILIATION_REQUIRED:
        sub.push_back(sig(1 * ms, T::SEND_UNKNOWN));
        break;
    case S::ACKNOWLEDGED:
    case S::CANCEL_REQUESTED:
    case S::CANCEL_PENDING:
    case S::CANCELLED:
        sub.push_back(sig(1 * ms, T::ACK));
        break;
    case S::PARTIALLY_FILLED:
        sub = {sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4)};
        break;
    case S::FILLED:
        sub = {sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4),
               fill(3 * ms, T::FULL_FILL, 6)};
        break;
    case S::REJECTED:
        sub.push_back(sig(1 * ms, T::REJECT));
        break;
    case S::EXPIRED:
        sub = {sig(1 * ms, T::ACK), sig(2 * ms, T::EXPIRY)};
        break;
    default:
        break;
    }
    if (cancel_approved) {
        sc.on_cancel = std::vector<ad::ScriptedEvent>{};
        if (s == S::CANCELLED) {
            sc.on_cancel->push_back(sig(1 * ms, T::CANCEL_CONFIRMED));
        }
    }
    if (s == S::RECONCILIATION_REQUIRED) {
        sc.on_query.push_back(ad::ScriptedQuery::of(QF::UNAVAILABLE));
    }

    // The event's script part.
    const std::int64_t answer_delay = t_event - t_cancel;  // From the cancel send.
    const std::int64_t venue_set = t_event - 5 * ms;       // FOUND states, lagged.
    switch (e) {
    case TE::ACK:
        sub.push_back(sig(t_event, T::ACK));
        break;
    case TE::VENUE_REJECT:
        sub.push_back(sig(t_event, T::REJECT));
        break;
    case TE::SEND_OUTCOME_UNKNOWN:
        sub.push_back(sig(t_event, T::SEND_UNKNOWN));
        break;
    case TE::EXPIRY:
        sub.push_back(sig(t_event, T::EXPIRY));
        break;
    case TE::PARTIAL_FILL:
        if (filled == order_qty) {
            sub[1] = sub[1].redelivered(d::Duration{t_event - 2 * ms});
        } else {
            sub.push_back(fill(t_event, T::PARTIAL_FILL, 1));
        }
        break;
    case TE::FULL_FILL:
        if (filled == order_qty) {
            sub[2] = sub[2].redelivered(d::Duration{t_event - 3 * ms});
        } else {
            sub.push_back(fill(t_event, T::FULL_FILL, order_qty - filled));
        }
        break;
    case TE::CANCEL_CONFIRMED:
        if (cancel_sent) {
            sc.on_cancel->push_back(sig(answer_delay, T::CANCEL_CONFIRMED));
        } else {
            sub.push_back(sig(t_event, T::CANCEL_CONFIRMED));
        }
        break;
    case TE::CANCEL_REJECTED_FILLED:
        if (cancel_sent) {
            sc.on_cancel->push_back(sig(answer_delay, T::CANCEL_REJECTED));
        } else {
            sub.push_back(sig(t_event, T::CANCEL_REJECTED));
        }
        break;
    case TE::QUERY_UNAVAILABLE:
        sc.on_query.push_back(ad::ScriptedQuery::of(QF::UNAVAILABLE));
        break;
    case TE::QUERY_NOT_FOUND:
        if (!pre_send(s)) {
            sc.on_query.push_back(ad::ScriptedQuery::of(QF::NOT_FOUND));
        }
        break;
    case TE::QUERY_FOUND_PARTIALLY_FILLED:
        if (!pre_send(s) && filled + 1 < order_qty) {
            sub.push_back(fill(venue_set, T::PARTIAL_FILL, 1).lagged(d::Duration{hour}));
        }
        break;
    case TE::QUERY_FOUND_FILLED:
        if (!pre_send(s) && filled < order_qty) {
            sub.push_back(
                fill(venue_set, T::FULL_FILL, order_qty - filled).lagged(d::Duration{hour}));
        }
        break;
    case TE::QUERY_FOUND_REJECTED:
        if (!pre_send(s)) {
            sub.push_back(sig(venue_set, T::REJECT).lagged(d::Duration{hour}));
        }
        break;
    case TE::CANCEL_TIMEOUT:
        sc.cancel_fate = ad::CancelFate::RESPONSES_LOST;
        break;
    default:
        break;
    }

    // The prefix.
    std::uint64_t id = 0;
    switch (s) {
    case S::INTENT_RECEIVED:
        id = drv.intent_only(sc, e == TE::RMS_REJECT ? inst_unlisted : inst_a);
        break;
    case S::RMS_REJECTED:
        id = drv.intent_only(sc, inst_unlisted);
        check(drv.evaluate_intent(id) == TE::RMS_REJECT, "prefix: RMS rejects");
        break;
    default:
        id = drv.approve(sc);
        if (s != S::RISK_APPROVED) {
            expect_accepted(drv.send(id), "prefix: send");
        }
        break;
    }
    if (!pre_send(s)) {
        drv.set_time(t0 + 5 * ms);
        expect_accepted(drv.step(), "prefix: venue events");
    }
    if (cancel_approved) {
        drv.set_time(t0 + t_cancel);
        drv.approve_cancel(id);
        if (cancel_sent) {
            expect_accepted(drv.send_cancel(id), "prefix: cancel sent");
            drv.set_time(t0 + t_cancel + 2 * ms);
            expect_accepted(drv.step(), "prefix: cancel answer");
        }
    }
    if (s == S::RECONCILIATION_REQUIRED) {
        drv.set_time(t0 + t_query);
        (void)drv.query(id);
    }
    Produced out{Producible::YES, std::nullopt, id, {}};
    for (const auto& t : drv.transitions()) {
        if (t.client_order_id.value() == id) {
            out.path.push_back(t.to);
        }
    }
    const S reached = drv.machine(id).state();
    check(reached == s, "prefix reaches " + name(s) + ", got " + name(reached));

    // The event.
    drv.set_time(e == TE::APPROVAL_EXPIRED ? t0 + 6 * sec : t0 + t_event);
    const std::size_t before = drv.transitions().size();
    const std::size_t delivered_before = drv.delivered().size();
    if (is_venue_event(e)) {
        expect_accepted(drv.step(), "event: step");
        if (pre_send(s)) {
            check(drv.delivered().size() == delivered_before,
                  "event: nothing is delivered for an order never sent");
        }
    } else if (is_query_event(e)) {
        // The answer is applied only if it is the event sought; any other
        // answer shows that this state cannot produce it.
        const auto answer = answer_of(drv.matcher().query_order(d::OrderId{id}));
        const auto input = answer ? drv.query_input(id, *answer) : std::nullopt;
        if (input && input->event == e) {
            (void)drv.apply(id, *input);
        }
    } else {
        switch (e) {
        case TE::DISCONNECT:
            drv.disconnect();
            break;
        case TE::RESTART:
            drv.restart();
            break;
        case TE::RMS_REJECT:
        case TE::RMS_APPROVE:
            if (s == S::INTENT_RECEIVED) {
                (void)drv.evaluate_intent(id);
            }
            break;
        case TE::SEND_ACCEPTED:
        case TE::APPROVAL_EXPIRED:
            if (s == S::RISK_APPROVED) {
                (void)drv.send(id);
            }
            break;
        case TE::SEND_BLOCKED:
            if (s == S::RISK_APPROVED) {
                drv.block_send(id);
            }
            break;
        case TE::CANCEL_APPROVED:
            if (s == S::ACKNOWLEDGED || s == S::PARTIALLY_FILLED) {
                drv.approve_cancel(id);
            }
            break;
        case TE::CANCEL_SENT:
            if (s == S::CANCEL_REQUESTED) {
                (void)drv.send_cancel(id);
            }
            break;
        case TE::CANCEL_TIMEOUT:
            drv.poll_timeouts();
            break;
        case TE::RECONCILIATION_RESOLVED:
            if (s == S::RECONCILIATION_REQUIRED) {
                (void)drv.resolve();
            }
            break;
        default:
            break;
        }
    }
    std::vector<d::OrderTransition> made;
    for (std::size_t i = before; i < drv.transitions().size(); ++i) {
        if (drv.transitions()[i].client_order_id.value() == id) {
            made.push_back(drv.transitions()[i]);
        }
    }
    if (made.size() == 1 && made[0].input.event == e) {
        out.transition = made[0];
        return out;
    }
    check(made.empty(), name(s) + " x " + name(e) + ": no other transition was produced");
    if (!is_unsolicited(e)) {
        out.kind = Producible::NOT_ATTEMPTED;
    } else if ((is_venue_event(e) || is_found_query(e)) && pre_send(s)) {
        out.kind = Producible::NO_VENUE_ORDER;
    } else if (e == TE::DISCONNECT || e == TE::RESTART) {
        check(drv.machine(id).state() == s, "connection event leaves a terminal order as is");
        out.kind = Producible::TERMINAL_UNTOUCHED;
    } else {
        out.kind = Producible::VENUE_CANNOT_REPORT;
    }
    return out;
}

// The partition stated independently: which (state, unsolicited event) pairs
// no adapter history can produce, and why.
Producible expected_kind(S s, TE e)
{
    if ((is_venue_event(e) || is_found_query(e)) && pre_send(s)) {
        return Producible::NO_VENUE_ORDER;
    }
    if ((e == TE::DISCONNECT || e == TE::RESTART) && d::is_terminal(s)) {
        return Producible::TERMINAL_UNTOUCHED;
    }
    // A venue order never returns to working after a fill or a terminal
    // event, and a late partial fill keeps a terminal venue state.
    const bool past_working = s == S::PARTIALLY_FILLED || s == S::FILLED || s == S::REJECTED ||
                              s == S::CANCELLED || s == S::EXPIRED;
    if (e == TE::QUERY_FOUND_WORKING && past_working) {
        return Producible::VENUE_CANNOT_REPORT;
    }
    if (e == TE::QUERY_FOUND_PARTIALLY_FILLED && past_working && s != S::PARTIALLY_FILLED) {
        return Producible::VENUE_CANNOT_REPORT;
    }
    return Producible::YES;
}

// ---------------------------------------------------------------------------
// Every section 2 row, driven end to end
// ---------------------------------------------------------------------------

struct Coverage {
    std::set<TE> events;
    std::set<S> states;
};

void test_documented_rows(const std::vector<Edge>& edges, Coverage& cov)
{
    std::set<std::size_t> rows_done;
    for (const Edge& edge : edges) {
        const std::string label =
            "row " + std::to_string(edge.row) + ": " + name(edge.from) + " x " + name(edge.event);
        if (edge.that_state) {
            continue;  // Driven below, once per resolution target.
        }
        const Produced p = produce(edge.from, edge.event);
        const bool ok = p.transition && p.transition->outcome == Outcome::APPLIED &&
                        p.transition->from == edge.from && p.transition->to == edge.to;
        check(ok, label + " -> " + name(edge.to) + " (" + std::string{to_string(p.kind)} + ")");
        if (ok) {
            rows_done.insert(edge.row);
            cov.events.insert(edge.event);
            cov.states.insert(edge.from);
            cov.states.insert(edge.to);
            for (const S s : p.path) {
                cov.states.insert(s);
            }
        }
    }

    // Row 26 continues: the fill after "rejected as already filled" -> FILLED.
    {
        Driver drv;
        drv.set_time(t0);
        const auto id =
            drv.place(script_of({sig(1 * ms, T::ACK), fill(14 * ms, T::FULL_FILL, order_qty)},
                                std::vector<ad::ScriptedEvent>{sig(2 * ms, T::CANCEL_REJECTED)}));
        drv.set_time(t0 + 2 * ms);
        expect_accepted(drv.step(), "row 26: ack");
        drv.set_time(t0 + t_cancel);
        drv.approve_cancel(id);
        expect_accepted(drv.send_cancel(id), "row 26: cancel");
        drv.set_time(t0 + t_cancel + 2 * ms);
        expect_accepted(drv.step(), "row 26: cancel rejected");
        check(drv.machine(id).state() == S::CANCEL_PENDING &&
                  drv.machine(id).cancel_rejected_as_filled(),
              "row 26: waits in CANCEL_PENDING for the fill");
        drv.set_time(t0 + 20 * ms);
        expect_accepted(drv.step(), "row 26: fill");
        check(drv.machine(id).state() == S::FILLED, "row 26: FILLED after the fill");
    }

    // Row 8, the other sources: the caller's send timeout over silence, with
    // the responses lost and with the request lost.
    for (const ad::SubmitFate fate :
         {ad::SubmitFate::RESPONSES_LOST, ad::SubmitFate::REQUEST_LOST}) {
        Driver drv;
        drv.set_time(t0);
        const auto id = drv.place(fate == ad::SubmitFate::RESPONSES_LOST
                                      ? script_of({sig(1 * ms, T::ACK)}, std::nullopt, fate)
                                      : script_of({}, std::nullopt, fate));
        drv.set_time(t0 + send_timeout - 1);
        expect_accepted(drv.step(), "row 8 timeout: step");
        drv.poll_timeouts();
        check(drv.machine(id).state() == S::SUBMISSION_PENDING, "row 8 timeout: inside the window");
        drv.set_time(t0 + send_timeout);
        expect_accepted(drv.step(), "row 8 timeout: step");
        drv.poll_timeouts();
        check(drv.machine(id).state() == S::SUBMITTED_UNKNOWN,
              "row 8 timeout: SEND_OUTCOME_UNKNOWN from silence");
    }

    // Row 29: RECONCILIATION_REQUIRED resolves to each state the venue can
    // report (set by events lagged an hour, so only the venue knows them).
    const std::vector<std::pair<S, std::vector<ad::ScriptedEvent>>> targets = {
        {S::ACKNOWLEDGED, {}},
        {S::PARTIALLY_FILLED, {fill(5 * ms, T::PARTIAL_FILL, 4).lagged(d::Duration{hour})}},
        {S::FILLED, {fill(5 * ms, T::FULL_FILL, order_qty).lagged(d::Duration{hour})}},
        {S::REJECTED, {sig(5 * ms, T::REJECT).lagged(d::Duration{hour})}},
        {S::CANCELLED, {sig(5 * ms, T::CANCEL_CONFIRMED).lagged(d::Duration{hour})}},
        {S::EXPIRED, {sig(5 * ms, T::EXPIRY).lagged(d::Duration{hour})}},
    };
    std::size_t resolved = 0;
    for (const auto& [target, later] : targets) {
        Driver drv;
        drv.set_time(t0);
        auto sc = adversarial(script_of({sig(1 * ms, T::SEND_UNKNOWN)}));
        for (const auto& ev : later) {
            sc.on_submit.push_back(ev);
        }
        sc.on_query = {ad::ScriptedQuery::of(QF::UNAVAILABLE)};
        const auto id = drv.place(sc);
        drv.set_time(t0 + 2 * ms);
        expect_accepted(drv.step(), "row 29: SEND_UNKNOWN");
        (void)drv.query(id);
        check(drv.machine(id).state() == S::RECONCILIATION_REQUIRED,
              "row 29: in RECONCILIATION_REQUIRED");
        drv.set_time(t0 + 10 * ms);
        check(drv.resolve() == 1u, "row 29: one resolution");
        const auto& ts = drv.transitions();
        const bool ok = !ts.empty() && ts.back().input.event == TE::RECONCILIATION_RESOLVED &&
                        ts.back().outcome == Outcome::APPLIED && ts.back().to == target;
        check(ok, "row 29: resolves to " + name(target));
        resolved += ok ? 1u : 0u;
        cov.states.insert(target);
    }
    if (resolved == targets.size()) {
        rows_done.insert(29);
        cov.events.insert(TE::RECONCILIATION_RESOLVED);
        cov.states.insert(S::RECONCILIATION_REQUIRED);
    }
    check(rows_done.size() == 29,
          "every section 2 row driven end to end, got " + std::to_string(rows_done.size()));
}

// ---------------------------------------------------------------------------
// Every unsolicited event in every state
// ---------------------------------------------------------------------------

void test_unsolicited_matrix(const std::vector<Edge>& edges, Coverage& cov)
{
    std::map<Producible, int> counts;
    std::map<Outcome, int> outcomes;
    for (const S s : d::all_order_states) {
        for (const TE e : d::all_order_transition_events) {
            if (!is_unsolicited(e)) {
                continue;
            }
            const std::string label = name(s) + " x " + name(e);
            const Produced p = produce(s, e);
            const Producible want = expected_kind(s, e);
            check(p.kind == want, label + ": " + std::string{to_string(want)} + ", got " +
                                      std::string{to_string(p.kind)});
            ++counts[p.kind];
            if (!p.transition) {
                continue;
            }
            const Expected x = oracle(edges, s, e);
            const auto& t = *p.transition;
            const bool ok = t.from == s && t.outcome == x.outcome && t.to == x.to;
            check(ok, label + ": " + std::string{d::to_string(x.outcome)} + " to " + name(x.to) +
                          ", got " + std::string{d::to_string(t.outcome)} + " to " + name(t.to));
            ++outcomes[t.outcome];
            cov.events.insert(e);
            cov.states.insert(s);
            cov.states.insert(t.to);
        }
    }
    const int cells = counts[Producible::YES] + counts[Producible::NO_VENUE_ORDER] +
                      counts[Producible::TERMINAL_UNTOUCHED] +
                      counts[Producible::VENUE_CANNOT_REPORT];
    check(cells == 14 * 16, "matrix: 14 states x 16 unsolicited events");
    check(counts[Producible::YES] == 169,
          "matrix: 169 cells produced, got " + std::to_string(counts[Producible::YES]));
    check(counts[Producible::NO_VENUE_ORDER] == 36, "matrix: 36 cells have no venue order");
    check(counts[Producible::TERMINAL_UNTOUCHED] == 10, "matrix: 10 terminal connection cells");
    check(counts[Producible::VENUE_CANNOT_REPORT] == 9, "matrix: 9 answers no venue can give");
    check(outcomes[Outcome::INVALID] > 0 && outcomes[Outcome::LATE_FILL_ANOMALY] == 6 &&
              outcomes[Outcome::APPLIED] > 0,
          "matrix: applied, invalid, and all 6 late-fill cells produced");
    std::printf("mock_adapter_test: matrix produced %d (applied %d, late fill %d, invalid %d)\n",
                counts[Producible::YES], outcomes[Outcome::APPLIED],
                outcomes[Outcome::LATE_FILL_ANOMALY], outcomes[Outcome::INVALID]);
}

void test_full_coverage(const Coverage& cov)
{
    for (const TE e : d::all_order_transition_events) {
        check(cov.events.contains(e), "event driven through the adapter: " + name(e));
    }
    for (const S s : d::all_order_states) {
        check(cov.states.contains(s), "state reached through the adapter: " + name(s));
    }
    check(cov.events.size() == 25 && cov.states.size() == 14, "all 25 events and 14 states");
}

// ---------------------------------------------------------------------------
// Unknown-state policy (order-state-machine.md section 4.1, U1-U5)
// ---------------------------------------------------------------------------

struct Path {
    std::string_view name;
    bool resolvable;  // The venue can settle the order.
};

// Places the subject order on instrument A, a bystander on instrument B
// (ACK, partial fill 4: long 4 on B), and drives the subject into
// SUBMITTED_UNKNOWN or RECONCILIATION_REQUIRED by one path.
std::uint64_t drive_path(Driver& drv, std::string_view path, std::uint64_t& bystander)
{
    drv.set_time(t0);
    bystander =
        drv.place(script_of({sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4)},
                            std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_CONFIRMED)}),
                  inst_b);
    drv.set_time(t0 + 3 * ms);
    expect_accepted(drv.step(), "path: bystander working");
    ad::OrderScript sc;
    std::uint64_t id = 0;
    if (path == "send_unknown_event") {
        id = drv.place(script_of({sig(1 * ms, T::SEND_UNKNOWN), sig(2 * ms, T::ACK)}));
        drv.set_time(t0 + 5 * ms);
        expect_accepted(drv.step(), "path: SEND_UNKNOWN");
        // The ack after SEND_UNKNOWN is invalid there: still unresolved.
    } else if (path == "timeout_responses_lost") {
        id = drv.place(
            script_of({sig(1 * ms, T::ACK)}, std::nullopt, ad::SubmitFate::RESPONSES_LOST));
        drv.set_time(t0 + 3 * ms + send_timeout);
        expect_accepted(drv.step(), "path: silence");
        drv.poll_timeouts();
    } else if (path == "timeout_request_lost") {
        id = drv.place(script_of({}, std::nullopt, ad::SubmitFate::REQUEST_LOST));
        drv.set_time(t0 + 3 * ms + send_timeout);
        expect_accepted(drv.step(), "path: silence");
        drv.poll_timeouts();
    } else if (path == "disconnect") {
        id = drv.place(script_of({sig(1 * ms, T::ACK), fill(5 * ms, T::FULL_FILL, order_qty)}));
        drv.set_time(t0 + 5 * ms);
        expect_accepted(drv.step(), "path: ack");
        drv.disconnect();
        drv.set_time(t0 + 10 * ms);
        drv.reconnect();
    } else if (path == "restart") {
        id = drv.place(script_of({sig(1 * ms, T::ACK), fill(5 * ms, T::FULL_FILL, order_qty)}));
        drv.set_time(t0 + 5 * ms);
        expect_accepted(drv.step(), "path: ack");
        drv.restart();
    } else if (path == "cancel_timeout") {
        sc = script_of({sig(1 * ms, T::ACK)},
                       std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_CONFIRMED)});
        sc.cancel_fate = ad::CancelFate::RESPONSES_LOST;
        id = drv.place(sc);
        drv.set_time(t0 + 5 * ms);
        expect_accepted(drv.step(), "path: ack");
        drv.approve_cancel(id);
        expect_accepted(drv.send_cancel(id), "path: cancel");
        drv.set_time(t0 + 5 * ms + cancel_timeout);
        expect_accepted(drv.step(), "path: silence");
        drv.poll_timeouts();
    } else if (path == "query_not_found") {
        sc = script_of({sig(1 * ms, T::SEND_UNKNOWN)});
        sc.on_query = {ad::ScriptedQuery::of(QF::NOT_FOUND)};
        id = drv.place(sc);
        drv.set_time(t0 + 5 * ms);
        expect_accepted(drv.step(), "path: SEND_UNKNOWN");
        drv.set_time(t0 + 5 * ms + not_found_window);
        (void)drv.query(id);
    } else if (path == "query_stale") {
        sc = script_of({sig(1 * ms, T::SEND_UNKNOWN)});
        sc.on_query = {ad::ScriptedQuery::stale(d::Duration{max_answer_age + 1})};
        id = drv.place(sc);
        drv.set_time(t0 + 15 * ms);
        expect_accepted(drv.step(), "path: SEND_UNKNOWN");
        (void)drv.query(id);  // Too old: QUERY_UNAVAILABLE.
    } else if (path == "invalid_duplicate") {
        id = drv.place(adversarial(
            script_of({sig(1 * ms, T::ACK),
                       fill(2 * ms, T::FULL_FILL, order_qty).redelivered(d::Duration{3 * ms})})));
        drv.set_time(t0 + 10 * ms);
        expect_accepted(drv.step(), "path: fill and its duplicate");
    } else if (path == "late_fill") {
        id = drv.place(adversarial(script_of(
            {sig(1 * ms, T::ACK), fill(3 * ms, T::PARTIAL_FILL, 4).lagged(d::Duration{10 * ms})},
            std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_CONFIRMED)})));
        drv.set_time(t0 + 4 * ms);
        expect_accepted(drv.step(), "path: ack");
        drv.approve_cancel(id);
        expect_accepted(drv.send_cancel(id), "path: cancel");
        drv.set_time(t0 + 20 * ms);
        expect_accepted(drv.step(), "path: confirmation then late fill");
    }
    return id;
}

void test_unknown_state_policy()
{
    const std::vector<Path> paths = {
        {"send_unknown_event", true},
        {"timeout_responses_lost", true},
        {"timeout_request_lost", false},
        {"disconnect", true},
        {"restart", true},
        {"cancel_timeout", true},
        {"query_not_found", true},
        {"query_stale", true},
        {"invalid_duplicate", true},
        {"late_fill", true},
    };
    for (const Path& path : paths) {
        // The duplicate path forwards duplicates (U5 needs the invalid input).
        Driver drv{path.name != "invalid_duplicate"};
        const std::string p{path.name};
        std::uint64_t bystander = 0;
        const std::uint64_t id = drive_path(drv, path.name, bystander);
        const std::uint64_t sends = drv.port().submits();
        const std::uint64_t cancels = drv.port().cancels();

        // U1: the subject is unresolved; a global block on every new
        // risk-increasing order, on any instrument and side.
        check(rc::is_unresolved(drv.machine(id).state()),
              p + ": U1 subject unresolved, got " + name(drv.machine(id).state()));
        check(drv.block_activations() == 1u, p + ": U1 the block activated once");
        check(drv.trading().reachable_state() == State::HALTED,
              p + ": U1 orchestration failed closed to HALTED");
        drv.set_time(t0 + 100 * ms);
        for (const auto& [instrument, side] : std::vector<std::pair<d::InstrumentId, d::Side>>{
                 {inst_a, d::Side::BUY}, {inst_a, d::Side::SELL}, {inst_b, d::Side::BUY}}) {
            check(rejected_for_reconciliation(drv.probe(instrument, side, 2)),
                  p + ": U1 new intent rejected with RMS_RECONCILIATION_REQUIRED");
        }
        // U2: the active risk config lists no pre-approved action, so a
        // risk-reducing order (sell 2 against long 4 on B) is refused too.
        check(rejected_for_reconciliation(drv.probe(inst_b, d::Side::SELL, 2)),
              p + ": U2 risk-reducing order refused (none pre-approved)");
        check(drv.port().submits() == sends, p + ": U1 zero further sends");

        // U3: no implied cancel-all: activation sent no cancel and the
        // bystander still works at the venue.
        check(drv.port().cancels() == cancels, p + ": U3 no cancel sent by the block");
        const auto by = answer_of(drv.matcher().query_order(d::OrderId{bystander}));
        check(by && by->order && by->order->state == S::PARTIALLY_FILLED,
              p + ": U3 bystander still working at the venue");

        // U2: cancellations and queries still go through the adapter. After
        // a connection event the bystander is itself unresolved, so there is
        // nothing to cancel until it is settled.
        if (drv.machine(bystander).state() == S::PARTIALLY_FILLED) {
            drv.approve_cancel(bystander);
            expect_accepted(drv.send_cancel(bystander), p + ": U2 cancel accepted while blocked");
            drv.set_time(t0 + 102 * ms);
            expect_accepted(drv.step(), p + ": U2 cancel answered");
            check(drv.machine(bystander).state() == S::CANCELLED, p + ": U2 bystander CANCELLED");
            check(drv.port().cancels() == cancels + 1, p + ": U2 exactly the one approved cancel");
        } else {
            check(path.name == "disconnect" || path.name == "restart",
                  p + ": U2 bystander unresolved only after a connection event");
            check(rc::is_unresolved(drv.machine(bystander).state()),
                  p + ": U2 bystander unresolved");
        }
        check(drv.matcher().query_venue().index() == 0, p + ": U2 venue query answered");
        check(answer_of(drv.matcher().query_order(d::OrderId{id})).has_value(),
              p + ": U2 order query answered");

        if (!path.resolvable) {
            // The venue never had it: nothing settles it; the block stays.
            (void)drv.recover();
            check(drv.resolve() == 0u, p + ": U4 nothing to resolve");
            check(!is_match(drv.reconcile()), p + ": U4 no MATCH");
            check(rejected_for_reconciliation(drv.probe(inst_a, d::Side::BUY, 2)) &&
                      drv.port().submits() == sends,
                  p + ": U4 still blocked, no send");
            continue;
        }

        // U4 (a): settle from the venue. Still blocked: HALTED.
        (void)drv.recover();
        check(drv.resolve() >= 1u, p + ": U4 resolution planned");
        check(drv.unresolved() == 0u, p + ": U4 (a) no unresolved order");
        // Enabling before the MATCH is refused (order (b) then (c)).
        (void)drv.enable(d::GlobalTradingState::PAPER);
        check(drv.trading().reachable_state() != State::PAPER,
              p + ": U4 human enable before MATCH does not enable");
        check(rejected_for_reconciliation(drv.probe(inst_a, d::Side::BUY, 2)),
              p + ": U4 blocked before MATCH");
        if (drv.trading().reachable_state() != State::RECONCILING) {
            (void)drv.recover();
        }
        // U4 (b): MATCH journaled, still blocked without the enable.
        check(is_match(drv.reconcile()), p + ": U4 (b) MATCH");
        check(rejected_for_reconciliation(drv.probe(inst_a, d::Side::BUY, 2)),
              p + ": U4 MATCH without the human enable still blocks");
        check(drv.port().submits() == sends, p + ": U4 still no send");
        // U4 (c): the human enable after the MATCH clears it.
        (void)drv.enable(d::GlobalTradingState::PAPER);
        check(drv.trading().reachable_state() == State::PAPER, p + ": U4 (c) human enable");
        drv.set_time(t0 + 200 * ms);
        const auto next = drv.place(script_of({sig(1 * ms, T::ACK)}));
        check(drv.port().submits() == sends + 1 && drv.tracks(next),
              p + ": U4 exactly one new send after clearing");

        // U5: an invalid transition re-activates the block.
        if (path.name == "invalid_duplicate") {
            const auto again = drv.place(adversarial(script_of(
                {fill(1 * ms, T::FULL_FILL, order_qty).redelivered(d::Duration{2 * ms})})));
            drv.set_time(t0 + 210 * ms);
            expect_accepted(drv.step(), p + ": U5 duplicate fill");
            check(drv.machine(again).state() == S::RECONCILIATION_REQUIRED,
                  p + ": U5 invalid transition -> RECONCILIATION_REQUIRED");
            check(drv.block_activations() == 2u && drv.trading().reachable_state() == State::HALTED,
                  p + ": U5 block re-activated, HALTED");
            check(rejected_for_reconciliation(drv.probe(inst_b, d::Side::BUY, 2)),
                  p + ": U5 new intents rejected again");
        }
    }
}

// ---------------------------------------------------------------------------
// Determinism
// ---------------------------------------------------------------------------

std::pair<std::optional<d::Sha256Digest>, std::vector<d::OrderTransition>> adversarial_day()
{
    Driver drv{false};
    drv.set_time(t0);
    const auto a1 = drv.place(adversarial(script_of(
        {sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 3).redelivered(d::Duration{4 * ms}),
         fill(4 * ms, T::PARTIAL_FILL, 2).lagged(d::Duration{9 * ms})},
        std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_CONFIRMED)})));
    auto lost = script_of({sig(1 * ms, T::ACK)},
                          std::vector<ad::ScriptedEvent>{sig(1 * ms, T::CANCEL_CONFIRMED)});
    lost.cancel_fate = ad::CancelFate::RESPONSES_LOST;
    const auto a2 = drv.place(lost, inst_b);
    for (std::int64_t step = 1; step <= 40; ++step) {
        drv.set_time(t0 + step * ms);
        (void)drv.step();
        if (step == 5) {
            drv.approve_cancel(a1);
            (void)drv.send_cancel(a1);
            drv.approve_cancel(a2);
            (void)drv.send_cancel(a2);
        }
        if (step == 30) {
            drv.restart();
        }
        drv.poll_timeouts();
    }
    return {drv.matcher().digest(), drv.transitions()};
}

void test_determinism()
{
    const auto first = adversarial_day();
    const auto second = adversarial_day();
    check(first.first.has_value() && first.first == second.first,
          "determinism: identical digest across runs");
    check(!first.second.empty() && first.second == second.second,
          "determinism: identical transitions across runs");
}

// ---------------------------------------------------------------------------
// Source scans: no ambient time, I/O, network, threads, or randomness in the
// matcher
// ---------------------------------------------------------------------------

constexpr std::string_view banned_tokens[] = {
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
};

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

void test_source_scan(const std::filesystem::path& root)
{
    const auto inc = root / "include" / "trading_platform";
    for (const auto& file : {inc / "adapters" / "simulated_matcher.hpp",
                             root / "src" / "adapter_sim_matcher" / "simulated_matcher.cpp",
                             inc / "execution" / "execution_port.hpp"}) {
        const std::string text = read_text(file);
        check(!text.empty(), "scanned " + file.string());
        for (const std::string& token : banned_tokens_in(text)) {
            check(false, "banned token '" + token + "' in " + file.string());
        }
    }
    // Positive controls.
    check(!banned_tokens_in(read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp"))
               .empty(),
          "scan detects file I/O in the file adapter (positive control)");
    check(!banned_tokens_in(read_text(inc / "adapters" / "system_clock.hpp")).empty(),
          "scan detects the wall-clock adapter (positive control)");
    check(!banned_tokens_in("std::thread t; s = socket(AF_INET, 0, 0);").empty(),
          "scan detects threads and sockets (positive control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: mock_adapter_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};
    const std::string doc = read_text(root / "docs" / "architecture" / "order-state-machine.md");
    check(doc.find("Terminal states accept no transitions except a **late fill**") !=
              std::string::npos,
          "section 2 states the late-fill rule the oracle uses");
    const auto edges = parse_edges(doc);

    test_script_validation();
    test_strict_unchanged();
    test_cancel_responses_lost();
    test_lagged_fill_after_cancel();
    test_redelivery();
    test_query_order();
    test_restart();
    Coverage cov;
    test_documented_rows(edges, cov);
    test_unsolicited_matrix(edges, cov);
    test_full_coverage(cov);
    test_unknown_state_policy();
    test_determinism();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("mock_adapter_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
