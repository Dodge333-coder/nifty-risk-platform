// Tests for the synthetic Symphony XTS v2 execution model (TPLAT-054; ADR-0003
// D12-D14 and Addendum 1: Symphony XTS is the sole execution venue, DhanHQ v2
// is market data only): the fixture checks; the UNCONFIRMED flag citations,
// checked against the sandbox header;
// the sandbox port alone (venue fill identifiers, redeliveries, response
// latency, rate limits, cancel and query modes, refusals and retries); every
// combination of the fixture flags end to end with the real RMS, kill switch,
// orchestration engine, trading state machine, and reconciliation engine,
// with the safety properties checked for each (nothing over-counted, nothing
// sent twice, no divergence that is neither failed closed nor detected by
// reconciliation) and run twice for determinism; the findings each flag
// exposes; kill-switch trips under the cancel and rate-limit flags; and the
// D14 source scans (no network, host names, endpoint paths, or
// credential-shaped strings; no ambient time, I/O, threads, or randomness).
// Self-contained and offline; no external test framework.
//
// Usage: xts_sandbox_test <repository root>
// The repository root is used only to read the sandbox sources and the
// architecture documents. Time comes only from a ManualClock; there are no
// threads and no network. All orders, scripts, fixtures, and identifiers are
// synthetic and built in memory; no value is a confirmed venue behaviour. The
// test writes no files. Checks are runtime code and are unaffected by NDEBUG
// (ADR-0002 decision 7).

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
#include <trading_platform/orchestration/orchestration.hpp>
#include <trading_platform/reconciliation/reconciliation_engine.hpp>
#include <trading_platform/rms/risk_config.hpp>
#include <trading_platform/rms/risk_engine.hpp>
#include <trading_platform/sandbox/synthetic_xts_v2.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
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
namespace r = trading_platform::rms;
namespace rc = trading_platform::reconciliation;
namespace sb = trading_platform::sandbox;

namespace {

using E = ex::ExecutionError;
using S = d::OrderState;
using State = d::ReachableTradingState;
using T = d::OrderEventType;
using TrE = d::TradingEvent;
using Status = o::SendRequestStatus;
using QS = o::QueryStatus;
using Rate = sb::RateLimitMode;
using Fill = sb::FillIdMode;
using Query = sb::QueryMode;
using Cancel = sb::CancelMode;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Numeric values are fixed.
static_assert(static_cast<int>(Rate::NONE) == 0 && static_cast<int>(Rate::REFUSE_CALL) == 1 &&
              static_cast<int>(Rate::REJECT_ORDER) == 2);
static_assert(static_cast<int>(Fill::PER_FILL) == 0 && static_cast<int>(Fill::PER_ORDER) == 1 &&
              static_cast<int>(Fill::ABSENT) == 2);
static_assert(static_cast<int>(Query::AUTHORITATIVE) == 0 &&
              static_cast<int>(Query::UNSUPPORTED) == 1 && static_cast<int>(Query::LAGGING) == 2);
static_assert(static_cast<int>(Cancel::CONFIRM) == 0 && static_cast<int>(Cancel::REJECT) == 1 &&
              static_cast<int>(Cancel::SILENT) == 2);
static_assert(static_cast<int>(sb::FixtureError::NEGATIVE_LATENCY) == 0 &&
              static_cast<int>(sb::FixtureError::UNDEFINED_MODE) == 1 &&
              static_cast<int>(sb::FixtureError::RATE_LIMIT_FIELDS) == 2 &&
              static_cast<int>(sb::FixtureError::VISIBILITY_FIELDS) == 3 &&
              static_cast<int>(sb::FixtureError::INVALID_IDENTITY) == 4);
static_assert(sb::rate_limit_mode_count == 3 && sb::fill_id_mode_count == 3 &&
              sb::query_mode_count == 3 && sb::cancel_mode_count == 3 &&
              sb::fixture_error_count == 5 && sb::fixture_flag_count == 5);
static_assert(sb::to_string(static_cast<Rate>(3)) == "INVALID");
static_assert(sb::to_string(static_cast<Fill>(3)) == "INVALID");
static_assert(sb::to_string(static_cast<Query>(3)) == "INVALID");
static_assert(sb::to_string(static_cast<Cancel>(3)) == "INVALID");
static_assert(sb::to_string(static_cast<sb::FixtureError>(5)) == "INVALID");

// Every flag is cited, in order, and labelled UNCONFIRMED.
constexpr bool citations_well_formed()
{
    if (sb::flag_citations.size() != sb::fixture_flag_count ||
        sb::unconfirmed_label != "UNCONFIRMED") {
        return false;
    }
    for (std::size_t i = 0; i < sb::flag_citations.size(); ++i) {
        const sb::FlagCitation& c = sb::flag_citations[i];
        if (static_cast<std::size_t>(c.flag) != i || c.label != "UNCONFIRMED" || c.name.empty() ||
            c.open_questions[0].empty() || c.questionnaire_items[0].empty()) {
            return false;
        }
    }
    return true;
}
static_assert(citations_well_formed());

// The sandbox is both ports, final, and has no default; the fixture has no
// defaults either (no value is confirmed).
static_assert(std::is_base_of_v<ex::ExecutionPort, sb::SyntheticXtsV2>);
static_assert(std::is_base_of_v<o::OrderQueryPort, sb::SyntheticXtsV2>);
static_assert(std::is_final_v<sb::SyntheticXtsV2>);
static_assert(!std::is_default_constructible_v<sb::SyntheticXtsV2>);
static_assert(!std::is_default_constructible_v<sb::XtsFixture>);

// Failures are values: every call is noexcept.
static_assert(noexcept(
    std::declval<sb::SyntheticXtsV2&>().submit(std::declval<const d::ExecutionRequest&>())));
static_assert(noexcept(std::declval<sb::SyntheticXtsV2&>().request_cancel(d::OrderId{1})));
static_assert(noexcept(std::declval<sb::SyntheticXtsV2&>().advance_to(d::Timestamp{0})));
static_assert(noexcept(std::declval<sb::SyntheticXtsV2&>().query_order(d::OrderId{1})));
static_assert(noexcept(std::declval<sb::SyntheticXtsV2&>().script_order(
    d::OrderId{1}, std::declval<sb::XtsOrderScript>())));
static_assert(noexcept(sb::check_fixture(std::declval<const sb::XtsFixture&>())));

// Nothing but an RMS-issued ExecutionRequest can be submitted.
template <typename Arg>
concept submittable =
    requires(sb::SyntheticXtsV2& sandbox, const Arg& arg) { sandbox.submit(arg); };
static_assert(submittable<d::ExecutionRequest>);
static_assert(!submittable<d::OrderIntent>);
static_assert(!submittable<d::OrderTerms>);
static_assert(!submittable<d::OrderId>);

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

// ---------------------------------------------------------------------------
// Fixtures (synthetic data only; no real limits, accounts, or venues)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_time = 1'700'000'000'000'000'000;
constexpr std::int64_t sec = 1'000'000'000;
constexpr std::int64_t ms = 1'000'000;
constexpr std::int64_t price_units = 1'000'000;  // 100.0000
constexpr std::int64_t order_qty = 10;

// Synthetic orchestration windows (Q03, Q06 unconfirmed).
constexpr std::int64_t send_window = 20 * ms;
constexpr std::int64_t cancel_window = 25 * ms;
constexpr std::int64_t answer_max_age = 5 * ms;
constexpr std::int64_t not_found_window = 50 * ms;
constexpr std::int64_t backoff = 10 * ms;
constexpr std::uint32_t max_attempts = 4;
constexpr std::uint32_t fill_capacity = 8;

constexpr d::ProducerId orchestration_source{54};
constexpr d::ProducerId kill_switch_source{40};
constexpr d::ProducerId platform_source{501};
constexpr d::ProducerId venue_source{502};
constexpr d::OperatorId operator_id{31};
constexpr d::InstrumentId inst_a{101};

d::Timestamp at(std::int64_t offset) { return d::Timestamp{base_time + offset}; }

d::Price px(std::int64_t units) { return d::Price::from_units(units); }

d::Money no_money() { return d::Money::from_units(0); }

d::ContractHeader header(std::uint64_t n, d::Timestamp when,
                         d::ProducerId producer = d::ProducerId{900})
{
    return d::ContractHeader::create(d::ContractId{n}, producer, d::SequenceNumber{n}, when)
        .value();
}

r::RiskConfig risk_config()
{
    r::RiskConfig c;
    c.version = d::ConfigVersion::create("RISK-XTS-1");
    c.schema_version = r::risk_config_schema_version;
    c.mode = State::PAPER;
    c.effective_from = d::Timestamp{base_time - 3'600 * sec};
    c.change_record_id = r::ChangeRecordId::create("CR-XTS-1");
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

o::OrchestrationConfig test_config()
{
    return o::OrchestrationConfig{*d::ConfigVersion::create("ORCH-XTS-1"),
                                  d::Duration{send_window},
                                  d::Duration{cancel_window},
                                  d::Duration{answer_max_age},
                                  d::Duration{not_found_window},
                                  d::Duration{backoff},
                                  max_attempts,
                                  fill_capacity};
}

d::ConfigRecord approved(const o::OrchestrationConfig& c)
{
    return d::ConfigRecord{c.version, o::config_checksum(c)};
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

sb::XtsOrderScript script_of(std::vector<ad::ScriptedEvent> on_submit,
                             ad::SubmitFate fate = ad::SubmitFate::DELIVERED)
{
    sb::XtsOrderScript s;
    s.on_submit = std::move(on_submit);
    s.fate = fate;
    return s;
}

sb::XtsOrderScript acked() { return script_of({sig(1 * ms, T::ACK)}); }

// ACK, a partial fill of 4 delivered twice (identical redelivery), and the
// final fill of 6.
sb::XtsOrderScript filled_with_redelivery()
{
    sb::XtsOrderScript s = script_of(
        {sig(1 * ms, T::ACK), fill(2 * ms, T::PARTIAL_FILL, 4).redelivered(d::Duration{1 * ms}),
         fill(4 * ms, T::FULL_FILL, 6)});
    s.adversarial = true;
    return s;
}

// The nominal fixture: one possibility for every flag, not the confirmed one.
sb::XtsFixture nominal()
{
    return sb::XtsFixture{d::Duration{0}, Rate::NONE,     0u,
                          d::Duration{0}, Fill::PER_FILL, Query::AUTHORITATIVE,
                          d::Duration{0}, Cancel::CONFIRM};
}

sb::XtsFixture with_rate(sb::XtsFixture f, Rate mode, std::uint32_t max, std::int64_t window)
{
    f.rate_limit = mode;
    f.max_actions_per_window = max;
    f.rate_window = d::Duration{window};
    return f;
}

sb::XtsFixture with_query(sb::XtsFixture f, Query mode, std::int64_t lag = 0)
{
    f.query = mode;
    f.query_visibility_lag = d::Duration{lag};
    return f;
}

sb::XtsFixture with_latency(sb::XtsFixture f, std::int64_t latency)
{
    f.response_latency = d::Duration{latency};
    return f;
}

sb::XtsFixture with_fill_ids(sb::XtsFixture f, Fill mode)
{
    f.fill_ids = mode;
    return f;
}

sb::XtsFixture with_cancel(sb::XtsFixture f, Cancel mode)
{
    f.cancel = mode;
    return f;
}

d::OrderTerms terms_of(std::int64_t quantity)
{
    return d::OrderTerms::create(inst_a, d::StrategyId{5}, d::Side::BUY, d::Quantity{quantity},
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

std::string fill_id_text(const d::OrderEvent& e)
{
    return e.venue_fill_id() ? std::string{e.venue_fill_id()->view()} : std::string{"<none>"};
}

class NullSink final : public ks::SecondarySink {
  public:
    void record_emergency(const ks::EmergencyRecord&) noexcept override {}
};

std::optional<sb::SyntheticXtsV2> make_sandbox(const d::Clock& clock, const sb::XtsFixture& f)
{
    auto made = sb::SyntheticXtsV2::create(clock, sim_identity, f);
    if (auto* sandbox = std::get_if<sb::SyntheticXtsV2>(&made)) {
        return std::move(*sandbox);
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Rig: the composition root of a test. The real RMS issues every request; the
// engine sends it through the real kill switch to the sandbox, which is also
// the engine's query port.
// ---------------------------------------------------------------------------

class Rig {
  public:
    explicit Rig(const sb::XtsFixture& fixture)
        : rms_{journal_, clock_, risk_config(), record_of(risk_config()), rms_identity},
          sandbox_{make_sandbox(clock_, fixture)},
          trading_{d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0))},
          recon_{rc::ReconciliationEngine::create(clock_, recon_identity, recon_policy)}
    {
        check(!rms_.config_error().has_value(), "rig: RMS config accepted");
        if (!sandbox_ || !recon_) {
            check(false, "rig: sandbox and reconciliation created");
            std::abort();
        }
        auto kill = ks::KillSwitchController::create(journal_, *sandbox_, sink_, clock_,
                                                     kill_switch_source, d::KillSwitchEpoch{1});
        if (!kill) {
            check(false, "rig: kill switch created");
            std::abort();
        }
        kill_.emplace(std::move(*kill));
        bring_up();
        const o::OrchestrationConfig config = test_config();
        auto engine =
            o::OrchestrationEngine::create(config, approved(config), journal_, *sandbox_, *sandbox_,
                                           *kill_, trading_, clock_, orchestration_source);
        if (!engine) {
            check(false, "rig: engine created");
            std::abort();
        }
        engine_.emplace(std::move(*engine));
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    o::OrchestrationEngine& engine() { return *engine_; }
    sb::SyntheticXtsV2& sandbox() { return *sandbox_; }
    ks::KillSwitchController& kill() { return *kill_; }
    d::TradingStateMachine& trading() { return trading_; }
    State trading_state() const { return trading_.reachable_state(); }

    void set_time(std::int64_t offset) { clock_.set_time(at(offset)); }
    d::Timestamp now() const { return clock_.peek(); }

    void bring_up()
    {
        (void)trading_.apply(d::TradingInput::signal(TrE::CONFIG_LOADED, now()));
        (void)trading_.apply(d::TradingInput::signal(TrE::SELF_TESTS_PASSED, now()));
        (void)trading_.apply(d::TradingInput::signal(TrE::WARMUP_COMPLETE, now()));
        rc::ReconciliationOutcome outcome =
            recon_->reconcile(rc::StateView{platform_source, now(), {}, {}}, external());
        check(is_match(outcome), "rig: bring-up MATCH");
        const auto input = rc::trading_input_for(outcome, trading_.reachable_state(), now());
        if (input) {
            (void)trading_.apply(*input);
        }
        (void)trading_.apply(d::TradingInput::mode_request(TrE::HUMAN_ENABLE, operator_id,
                                                           d::GlobalTradingState::PAPER, now()));
        check(trading_state() == State::PAPER, "rig: bring-up to PAPER");
    }

    const d::OrderStateMachine* machine(std::uint64_t id) const
    {
        return engine_->order(d::OrderId{id});
    }
    S state(std::uint64_t id) const
    {
        const d::OrderStateMachine* m = machine(id);
        check(m != nullptr, "rig: order " + std::to_string(id) + " is held");
        return m != nullptr ? m->state() : S::RECONCILIATION_REQUIRED;
    }
    std::int64_t filled(std::uint64_t id) const
    {
        const d::OrderStateMachine* m = machine(id);
        return m != nullptr ? m->cumulative_filled().value() : 0;
    }

    std::int64_t net_position() const
    {
        std::int64_t net = 0;
        for (const d::OrderId id : engine_->order_ids()) {
            net += filled(id.value());
        }
        return net;
    }

    // An approved request for the next client order ID; its script, if any,
    // registered at the sandbox.
    std::optional<d::ExecutionRequest> approve(std::optional<sb::XtsOrderScript> script,
                                               std::int64_t qty = order_qty)
    {
        const std::uint64_t id = next_client_;
        if (script) {
            check(!sandbox_->script_order(d::OrderId{id}, std::move(*script)).has_value(),
                  "rig: script for order " + std::to_string(id));
        }
        const d::Timestamp t = now();
        const std::uint64_t intent = next_intent_++;
        const auto order_intent =
            d::OrderIntent::create(header(intent * 10 + 1, t), d::IntentId{intent}, terms_of(qty))
                .value();
        const auto market =
            d::MarketState::create(header(intent * 10 + 2, t), inst_a, px(price_units), t,
                                   d::Duration{0}, d::MarketValidity{true, true, true})
                .value();
        const auto position = d::PositionSnapshot::create(
                                  header(intent * 10 + 3, t), inst_a, d::PositionSource::INTERNAL,
                                  d::Quantity{net_position()}, 0u, no_money(), no_money(), t)
                                  .value();
        std::int64_t working_buy = 0;
        std::uint32_t open = 0;
        std::vector<d::OrderId> live;
        for (const d::OrderId oid : engine_->order_ids()) {
            const d::OrderStateMachine* m = machine(oid.value());
            if (m == nullptr || d::is_terminal(m->state()) || m->state() == S::INTENT_RECEIVED) {
                continue;
            }
            ++open;
            live.push_back(oid);
            working_buy += m->remaining_quantity().value();
        }
        const r::RiskInputs inputs{
            .intent = order_intent,
            .market = market,
            .position = position,
            .working_buy_quantity = d::Quantity{working_buy},
            .working_sell_quantity = d::Quantity{0},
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
        const auto res = rms_.evaluate_order(inputs, trading_.reachable_state());
        if (res.status != r::EvaluationStatus::APPROVED || !res.request) {
            check(false, "rig: order " + std::to_string(id) + " approved");
            return std::nullopt;
        }
        check(res.request->client_order_id().value() == id,
              "rig: RMS issues the predicted client order ID");
        ++next_client_;
        return *res.request;
    }

    // approve() then send_request(); the client order ID and the status.
    std::pair<std::uint64_t, Status> send(sb::XtsOrderScript script)
    {
        const auto request = approve(std::move(script));
        if (!request) {
            return {0, Status::ENGINE_UNAVAILABLE};
        }
        return {request->client_order_id().value(), engine_->send_request(*request).status};
    }

    std::uint64_t place(sb::XtsOrderScript script)
    {
        const auto [id, status] = send(std::move(script));
        check(status == Status::SENT, "rig: order " + std::to_string(id) + " SENT");
        return id;
    }

    std::optional<ex::ExecutionError> poll_at(std::int64_t offset)
    {
        set_time(offset);
        return engine_->poll();
    }

    // Polls every millisecond from `from` to `to`, both included.
    void poll_through(std::int64_t from, std::int64_t to)
    {
        for (std::int64_t t = from; t <= to; t += ms) {
            (void)poll_at(t);
        }
    }

    std::optional<ad::VenueOrder> venue_order(std::uint64_t id)
    {
        auto view = sandbox_->query_venue();
        if (const auto* v = std::get_if<ad::VenueView>(&view)) {
            for (const ad::VenueOrder& vo : v->orders) {
                if (vo.client_order_id.value() == id) {
                    return vo;
                }
            }
        }
        return std::nullopt;
    }

    rc::StateView internal() const
    {
        rc::StateView v{platform_source, now(), {}, {}};
        for (const d::OrderId id : engine_->order_ids()) {
            const d::OrderStateMachine* m = machine(id.value());
            v.orders.push_back(rc::OrderRecord{id, m->terms().instrument(), m->terms().side(),
                                               m->ordered_quantity(), m->state(),
                                               m->cumulative_filled()});
        }
        if (!v.orders.empty()) {
            v.positions.push_back(pos(inst_a, net_position(), d::PositionSource::INTERNAL, now()));
        }
        return v;
    }

    std::optional<rc::StateView> external()
    {
        auto answer = sandbox_->query_venue();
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

    // Compares the engine with the venue without changing the trading state.
    rc::ReconciliationOutcome compare() { return recon_->reconcile(internal(), external()); }

    // Compares and applies the outcome to the trading state machine.
    rc::ReconciliationOutcome reconcile()
    {
        rc::ReconciliationOutcome outcome = compare();
        const auto input = rc::trading_input_for(outcome, trading_.reachable_state(), now());
        if (input) {
            (void)trading_.apply(*input);
        }
        return outcome;
    }

  private:
    d::ManualClock clock_{at(0)};
    a::MemoryJournal journal_;
    r::RiskEngine rms_;
    std::optional<sb::SyntheticXtsV2> sandbox_;
    NullSink sink_;
    std::optional<ks::KillSwitchController> kill_;
    d::TradingStateMachine trading_;
    std::optional<rc::ReconciliationEngine> recon_;
    std::optional<o::OrchestrationEngine> engine_;
    std::uint64_t next_intent_ = 1;
    std::uint64_t next_client_ = rms_identity.first_client_order_id.value();
};

std::vector<d::OrderEvent> events_of(const ex::EventBatch& batch)
{
    check(batch.has_value(), "advance_to returned events");
    return batch.has_value() ? batch.events() : std::vector<d::OrderEvent>{};
}

std::vector<T> types_of(const std::vector<d::OrderEvent>& events)
{
    std::vector<T> out;
    for (const d::OrderEvent& e : events) {
        out.push_back(e.type());
    }
    return out;
}

// ---------------------------------------------------------------------------
// Fixture checks
// ---------------------------------------------------------------------------

void test_fixture_checks()
{
    check(!sb::check_fixture(nominal()).has_value(), "fixture: nominal accepted");
    auto f = nominal();
    f.response_latency = d::Duration{-1};
    check(sb::check_fixture(f) == sb::FixtureError::NEGATIVE_LATENCY, "fixture: negative latency");
    f.rate_limit = static_cast<Rate>(3);
    check(sb::check_fixture(f) == sb::FixtureError::NEGATIVE_LATENCY,
          "fixture: first problem reported first");
    for (int k = 0; k < 4; ++k) {
        auto g = nominal();
        switch (k) {
        case 0:
            g.rate_limit = static_cast<Rate>(3);
            break;
        case 1:
            g.fill_ids = static_cast<Fill>(3);
            break;
        case 2:
            g.query = static_cast<Query>(3);
            break;
        default:
            g.cancel = static_cast<Cancel>(3);
            break;
        }
        check(sb::check_fixture(g) == sb::FixtureError::UNDEFINED_MODE,
              "fixture: undefined mode " + std::to_string(k));
    }
    const auto rate_error = [](Rate mode, std::uint32_t max, std::int64_t window) {
        return sb::check_fixture(with_rate(nominal(), mode, max, window));
    };
    check(rate_error(Rate::NONE, 1u, 0) == sb::FixtureError::RATE_LIMIT_FIELDS &&
              rate_error(Rate::NONE, 0u, 1) == sb::FixtureError::RATE_LIMIT_FIELDS &&
              rate_error(Rate::REFUSE_CALL, 0u, sec) == sb::FixtureError::RATE_LIMIT_FIELDS &&
              rate_error(Rate::REFUSE_CALL, 1u, 0) == sb::FixtureError::RATE_LIMIT_FIELDS &&
              rate_error(Rate::REJECT_ORDER, 1u, -1) == sb::FixtureError::RATE_LIMIT_FIELDS,
          "fixture: rate-limit fields must fit the mode");
    check(!rate_error(Rate::REFUSE_CALL, 1u, 1).has_value() &&
              !rate_error(Rate::REJECT_ORDER, 5u, sec).has_value(),
          "fixture: limited modes accepted");
    check(sb::check_fixture(with_query(nominal(), Query::AUTHORITATIVE, 1)) ==
                  sb::FixtureError::VISIBILITY_FIELDS &&
              sb::check_fixture(with_query(nominal(), Query::UNSUPPORTED, 1)) ==
                  sb::FixtureError::VISIBILITY_FIELDS &&
              sb::check_fixture(with_query(nominal(), Query::LAGGING, 0)) ==
                  sb::FixtureError::VISIBILITY_FIELDS &&
              sb::check_fixture(with_query(nominal(), Query::LAGGING, -1)) ==
                  sb::FixtureError::VISIBILITY_FIELDS,
          "fixture: visibility lag must fit the query mode");
    check(!sb::check_fixture(with_query(nominal(), Query::LAGGING, 1)).has_value(),
          "fixture: LAGGING with a positive lag accepted");

    d::ManualClock clock{at(0)};
    const ad::SimulatedMatcherIdentity bad{d::ProducerId{0}, d::ContractId{1},
                                           d::SequenceNumber{1}};
    auto made = sb::SyntheticXtsV2::create(clock, bad, nominal());
    check(std::holds_alternative<sb::FixtureError>(made) &&
              std::get<sb::FixtureError>(made) == sb::FixtureError::INVALID_IDENTITY,
          "create: invalid identity refused");
    made = sb::SyntheticXtsV2::create(clock, sim_identity, f);
    check(std::holds_alternative<sb::FixtureError>(made) &&
              std::get<sb::FixtureError>(made) == sb::FixtureError::NEGATIVE_LATENCY,
          "create: the fixture's problem is reported");
    const auto good = with_rate(with_latency(nominal(), 3 * ms), Rate::REJECT_ORDER, 2u, sec);
    made = sb::SyntheticXtsV2::create(clock, sim_identity, good);
    const auto* sandbox = std::get_if<sb::SyntheticXtsV2>(&made);
    check(sandbox != nullptr && sandbox->fixture() == good && !sandbox->failed() &&
              sandbox->counters() == sb::XtsCounters{},
          "create: a usable fixture gives a sandbox holding it");

    // Names are distinct and defined.
    std::set<std::string_view> names;
    for (std::uint8_t v = 0; v < 3; ++v) {
        names.insert(sb::to_string(static_cast<Rate>(v)));
        names.insert(sb::to_string(static_cast<Fill>(v)));
        names.insert(sb::to_string(static_cast<Query>(v)));
        names.insert(sb::to_string(static_cast<Cancel>(v)));
    }
    for (std::uint8_t v = 0; v < sb::fixture_error_count; ++v) {
        names.insert(sb::to_string(static_cast<sb::FixtureError>(v)));
    }
    check(names.size() == 17u && !names.contains("INVALID"), "fixture: names distinct");
}

// ---------------------------------------------------------------------------
// Citations: every UNCONFIRMED flag is documented in the sandbox header with
// its open questions
// ---------------------------------------------------------------------------

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

void test_citations(const std::filesystem::path& root)
{
    const std::string sandbox_header =
        read_text(root / "include" / "trading_platform" / "sandbox" / "synthetic_xts_v2.hpp");
    std::set<std::string_view> names;
    for (const sb::FlagCitation& c : sb::flag_citations) {
        names.insert(c.name);
        std::vector<std::string_view> qs;
        for (const std::string_view q : c.open_questions) {
            if (!q.empty()) {
                qs.push_back(q);
            }
        }
        // The header documents the flag with its open questions.
        std::string doc = std::string{c.name} + " (" + std::string{qs.at(0)};
        if (qs.size() > 1) {
            doc += ", " + std::string{qs[1]};
        }
        doc += ")";
        check(sandbox_header.find(doc) != std::string::npos, "citation: header documents " + doc);
    }
    check(names.size() == sb::fixture_flag_count, "citation: flag names distinct");

    // Addendum 1: no Dhan execution model exists in production code.
    std::size_t scanned = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            ++scanned;
            check(read_text(it->path()).find("SyntheticDhan") == std::string::npos,
                  "no Dhan execution model in " + it->path().string());
        }
    }
    check(scanned > 30u, "production sources scanned for a Dhan execution model");
    const std::string adr =
        read_text(root / "docs" / "adr" / "0003-phase-5-architecture-and-broker-sandbox.md");
    const std::size_t addendum_at = adr.find("Addendum 1: Execution Venue Scope Optimization");
    check(addendum_at != std::string::npos, "ADR-0003 records Addendum 1");
    // Addendum 1 runs up to Addendum 2 (TPLAT-069), which is ratified separately.
    const std::size_t addendum2_at = adr.find("## Addendum 2:");
    const std::string addendum = addendum_at == std::string::npos
                                     ? std::string{}
                                     : adr.substr(addendum_at, addendum2_at == std::string::npos ||
                                                                       addendum2_at < addendum_at
                                                                   ? std::string::npos
                                                                   : addendum2_at - addendum_at);
    check(addendum.find("ACCEPTED (see Addendum acceptance record)") != std::string::npos &&
              addendum.find("### Addendum acceptance record") != std::string::npos &&
              addendum.find("REV-TPLAT-054-01") != std::string::npos &&
              addendum.find("`3427d69`") != std::string::npos,
          "ADR-0003 Addendum 1 is ratified (REV-TPLAT-054-01, 3427d69)");
    check(addendum.find("- [ ]") == std::string::npos,
          "ADR-0003 Addendum 1 has no unticked acceptance criterion");
    check(addendum.find("RATIFICATION PENDING HUMAN OWNER COMMIT") == std::string::npos,
          "ADR-0003 no longer records Addendum 1 as pending ratification");
    const std::string addendum2 =
        addendum2_at == std::string::npos ? std::string{} : adr.substr(addendum2_at);
    check(addendum2.find("ACCEPTED (see Addendum acceptance record)") != std::string::npos &&
              addendum2.find("### Addendum acceptance record") != std::string::npos &&
              addendum2.find("REV-TPLAT-069-01") != std::string::npos &&
              addendum2.find("`a498db4`") != std::string::npos,
          "ADR-0003 Addendum 2 is ratified (REV-TPLAT-069-01, a498db4)");
    check(addendum2.find("- [ ]") == std::string::npos,
          "ADR-0003 Addendum 2 has no unticked acceptance criterion");
    check(addendum2.find("RATIFICATION PENDING HUMAN OWNER COMMIT") == std::string::npos,
          "ADR-0003 no longer records Addendum 2 as pending ratification");
}

// ---------------------------------------------------------------------------
// The sandbox port alone (requests issued by the real RMS, submitted directly)
// ---------------------------------------------------------------------------

void test_fill_ids()
{
    for (const Fill mode : {Fill::PER_FILL, Fill::PER_ORDER, Fill::ABSENT}) {
        const std::string tag = "fill ids " + std::string{sb::to_string(mode)} + ": ";
        Rig rig{with_fill_ids(nominal(), mode)};
        auto& sandbox = rig.sandbox();
        const auto first = rig.approve(filled_with_redelivery());
        const auto second = rig.approve(script_of({fill(1 * ms, T::FULL_FILL, order_qty)}));
        check(first && second && !sandbox.submit(*first) && !sandbox.submit(*second),
              tag + "both accepted");
        const auto events = events_of(sandbox.advance_to(at(10 * ms)));
        check(types_of(events) == std::vector<T>{T::ACK, T::FULL_FILL, T::PARTIAL_FILL,
                                                 T::PARTIAL_FILL, T::FULL_FILL},
              tag + "delivery order");
        if (events.size() != 5u) {
            continue;
        }
        const d::OrderEvent& ack = events[0];
        const d::OrderEvent& other = events[1];
        const d::OrderEvent& partial = events[2];
        const d::OrderEvent& again = events[3];
        const d::OrderEvent& last = events[4];
        check(!ack.venue_fill_id().has_value(), tag + "no identifier on a non-fill");
        check(again == partial, tag + "a redelivery is identical, identifier included");
        switch (mode) {
        case Fill::PER_FILL:
            check(fill_id_text(partial) == "XTS-TRD-9000-1" &&
                      fill_id_text(last) == "XTS-TRD-9000-2" &&
                      fill_id_text(other) == "XTS-TRD-9001-1",
                  tag + "one synthetic identifier per fill, numbered per order");
            check(sandbox.counters().fill_ids_attached == 4u, tag + "identifiers counted");
            break;
        case Fill::PER_ORDER:
            check(fill_id_text(partial) == "XTS-TRD-9000-1" &&
                      fill_id_text(last) == "XTS-TRD-9000-1" &&
                      fill_id_text(other) == "XTS-TRD-9001-1",
                  tag + "one identifier for every fill of an order");
            check(sandbox.counters().fill_ids_attached == 4u, tag + "identifiers counted");
            break;
        case Fill::ABSENT:
            check(!partial.venue_fill_id() && !last.venue_fill_id() && !other.venue_fill_id(),
                  tag + "no identifier");
            check(sandbox.counters().fill_ids_attached == 0u, tag + "none counted");
            break;
        }
        check(sandbox.counters().fills_delivered == 4u, tag + "fills counted");
        // Every other field is the matcher's.
        check(partial.client_order_id() == d::OrderId{9000} &&
                  partial.fill_quantity().value() == 4 && partial.event_time() == at(2 * ms) &&
                  partial.external_order_id().has_value(),
              tag + "the matcher's fields are kept");
    }
}

void test_latency()
{
    Rig rig{with_latency(nominal(), 7 * ms)};
    auto& sandbox = rig.sandbox();
    const auto request = rig.approve(acked());
    check(request && !sandbox.submit(*request), "latency: accepted");
    check(events_of(sandbox.advance_to(at(8 * ms - 1))).empty(), "latency: nothing at -1 ns");
    const auto ack = events_of(sandbox.advance_to(at(8 * ms)));
    check(types_of(ack) == std::vector<T>{T::ACK} && ack[0].event_time() == at(8 * ms),
          "latency: the ACK is due after the response latency");
    rig.set_time(10 * ms);
    check(!sandbox.request_cancel(d::OrderId{9000}), "latency: cancel sent");
    check(events_of(sandbox.advance_to(at(17 * ms - 1))).empty(),
          "latency: no cancel answer at -1 ns");
    check(types_of(events_of(sandbox.advance_to(at(17 * ms)))) ==
              std::vector<T>{T::CANCEL_CONFIRMED},
          "latency: the cancel answer is delayed too");

    // A delay that overflows with the latency is refused when scripted.
    Rig huge{with_latency(nominal(), std::numeric_limits<std::int64_t>::max())};
    check(huge.sandbox().script_order(d::OrderId{9000}, acked()) == E::TIME_OVERFLOW,
          "latency: overflowing delay refused");
    check(!huge.sandbox().script_order(d::OrderId{9000}, script_of({sig(0, T::ACK)})),
          "latency: a zero delay with the largest latency fits");
}

void test_rate_limits()
{
    {
        Rig rig{with_rate(nominal(), Rate::REFUSE_CALL, 2u, 100 * ms)};
        auto& sandbox = rig.sandbox();
        std::vector<d::ExecutionRequest> requests;
        for (int k = 0; k < 4; ++k) {
            auto request = rig.approve(acked());
            check(request.has_value(), "refuse: approved");
            if (request) {
                requests.push_back(*request);
            }
        }
        if (requests.size() != 4u) {
            return;
        }
        check(!sandbox.submit(requests[0]) && !sandbox.submit(requests[1]),
              "refuse: two submits within the limit");
        check(sandbox.submit(requests[2]) == E::VENUE_UNREACHABLE && !sandbox.failed(),
              "refuse: the third is refused as VENUE_UNREACHABLE and nothing latches");
        rig.set_time(100 * ms - 1);
        check(sandbox.submit(requests[2]) == E::VENUE_UNREACHABLE,
              "refuse: still refused at -1 ns of the window");
        check(sandbox.request_cancel(d::OrderId{9000}) == E::VENUE_UNREACHABLE,
              "refuse: a cancel over the limit is refused");
        rig.set_time(100 * ms);
        check(!sandbox.submit(requests[2]), "refuse: accepted once the window passed");
        check(!sandbox.request_cancel(d::OrderId{9000}), "refuse: cancel accepted");
        check(sandbox.submit(requests[3]) == E::VENUE_UNREACHABLE,
              "refuse: the refused calls did not count, the accepted ones did");
        const auto c = sandbox.counters();
        check(c.submits_accepted == 3u && c.submits_refused_by_rate_limit == 3u &&
                  c.cancels_accepted == 1u && c.cancels_refused_by_rate_limit == 1u &&
                  c.orders_rejected_by_rate_limit == 0u,
              "refuse: counters");
        check(!rig.venue_order(9003).has_value() && rig.venue_order(9002).has_value(),
              "refuse: a refused order never reaches the venue");
    }
    {
        Rig rig{with_rate(with_latency(nominal(), 2 * ms), Rate::REJECT_ORDER, 1u, 50 * ms)};
        auto& sandbox = rig.sandbox();
        const auto first = rig.approve(acked());
        const auto second = rig.approve(filled_with_redelivery());
        check(first && second && !sandbox.submit(*first) && !sandbox.submit(*second),
              "reject: both accepted");
        rig.set_time(5 * ms);
        const auto events = events_of(sandbox.advance_to(at(5 * ms)));
        check(types_of(events) == std::vector<T>{T::REJECT, T::ACK} &&
                  events[0].client_order_id() == d::OrderId{9001} &&
                  events[0].event_time() == at(2 * ms),
              "reject: the order over the limit is rejected after the latency, its script unused");
        const auto venue = rig.venue_order(9001);
        check(venue && venue->state == S::REJECTED, "reject: the venue holds it rejected");
        check(sandbox.request_cancel(d::OrderId{9000}) == E::VENUE_UNREACHABLE,
              "reject: a cancel over the limit is refused in this mode too");
        const auto c = sandbox.counters();
        check(c.submits_accepted == 2u && c.orders_rejected_by_rate_limit == 1u &&
                  c.cancels_refused_by_rate_limit == 1u,
              "reject: counters");
    }
    // The REJECT is delivered whatever the caller scripted for the order's
    // fate: the rejection replaces the whole script.
    for (const ad::SubmitFate fate :
         {ad::SubmitFate::RESPONSES_LOST, ad::SubmitFate::REQUEST_LOST}) {
        Rig rig{with_rate(nominal(), Rate::REJECT_ORDER, 1u, 50 * ms)};
        auto& sandbox = rig.sandbox();
        const auto first = rig.approve(acked());
        const bool lost = fate == ad::SubmitFate::REQUEST_LOST;
        const auto second =
            rig.approve(script_of(lost ? std::vector<ad::ScriptedEvent>{}
                                       : std::vector<ad::ScriptedEvent>{sig(1 * ms, T::ACK)},
                                  fate));
        check(first && second && !sandbox.submit(*first) && !sandbox.submit(*second),
              "reject, lost fate: both accepted");
        rig.set_time(5 * ms);
        const auto events = events_of(sandbox.advance_to(at(5 * ms)));
        check(events.size() == 2u && events[0].type() == T::REJECT &&
                  events[0].client_order_id() == d::OrderId{9001},
              "reject, lost fate: the REJECT is delivered");
    }
}

void test_cancel_modes()
{
    for (const Cancel mode : {Cancel::CONFIRM, Cancel::REJECT, Cancel::SILENT}) {
        const std::string tag = "cancel " + std::string{sb::to_string(mode)} + ": ";
        Rig rig{with_cancel(nominal(), mode)};
        auto& sandbox = rig.sandbox();
        const auto request = rig.approve(acked());
        check(request && !sandbox.submit(*request), tag + "accepted");
        (void)sandbox.advance_to(at(1 * ms));
        rig.set_time(2 * ms);
        check(!sandbox.request_cancel(d::OrderId{9000}), tag + "cancel sent");
        rig.set_time(10 * ms);  // The venue view reads the clock: never behind advance_to.
        const auto answer = types_of(events_of(sandbox.advance_to(at(10 * ms))));
        const auto venue = rig.venue_order(9000);
        switch (mode) {
        case Cancel::CONFIRM:
            check(answer == std::vector<T>{T::CANCEL_CONFIRMED} && venue &&
                      venue->state == S::CANCELLED,
                  tag + "confirmed");
            break;
        case Cancel::REJECT:
            check(answer == std::vector<T>{T::CANCEL_REJECTED} && venue &&
                      venue->state == S::ACKNOWLEDGED,
                  tag + "rejected; the order stays working");
            break;
        case Cancel::SILENT:
            check(answer.empty() && venue && venue->state == S::CANCELLED,
                  tag + "cancelled at the venue, no answer delivered");
            break;
        }
        check(sandbox.request_cancel(d::OrderId{9000}) == E::DUPLICATE_CANCEL,
              tag + "a second cancel is the matcher's DUPLICATE_CANCEL");
    }
    // A lost request has no cancel responses.
    Rig rig{nominal()};
    const auto request = rig.approve(script_of({}, ad::SubmitFate::REQUEST_LOST));
    check(request && !rig.sandbox().submit(*request), "lost request: accepted");
    check(rig.sandbox().request_cancel(d::OrderId{9000}) == E::CANCEL_NOT_SCRIPTED,
          "lost request: cancel refused");
}

void test_query_modes()
{
    {
        Rig rig{nominal()};
        auto& sandbox = rig.sandbox();
        auto script = acked();
        script.on_query = {ad::ScriptedQuery::of(ad::QueryFault::UNAVAILABLE)};
        const auto request = rig.approve(script);
        check(sandbox.query_order(d::OrderId{9000}).status == QS::NOT_FOUND,
              "authoritative: NOT_FOUND before the submit");
        check(request && !sandbox.submit(*request), "authoritative: accepted");
        rig.set_time(2 * ms);
        check(sandbox.query_order(d::OrderId{9000}) ==
                  o::OrderQueryAnswer{QS::UNAVAILABLE, at(2 * ms), std::nullopt, d::Quantity{0}},
              "authoritative: the scripted fault first");
        check(sandbox.query_order(d::OrderId{9000}) ==
                  o::OrderQueryAnswer{QS::FOUND, at(2 * ms), S::ACKNOWLEDGED, d::Quantity{0}},
              "authoritative: then the venue's record");
        check(sandbox.query_order(d::OrderId{777}).status == QS::NOT_FOUND,
              "authoritative: unknown order NOT_FOUND");
        check(!sandbox.disconnect(), "authoritative: disconnected");
        rig.set_time(3 * ms);
        check(sandbox.query_order(d::OrderId{9000}) ==
                  o::OrderQueryAnswer{QS::UNAVAILABLE, at(3 * ms), std::nullopt, d::Quantity{0}},
              "authoritative: UNAVAILABLE while disconnected");
        check(!sandbox.reconnect(), "authoritative: reconnected");
        // A filled order reports the venue's filled quantity.
        const auto filled = rig.approve(filled_with_redelivery());
        check(filled && !sandbox.submit(*filled), "authoritative: filled order accepted");
        rig.set_time(20 * ms);
        (void)sandbox.advance_to(at(20 * ms));
        check(sandbox.query_order(d::OrderId{9001}) ==
                  o::OrderQueryAnswer{QS::FOUND, at(20 * ms), S::FILLED, d::Quantity{order_qty}},
              "authoritative: FOUND FILLED with the venue's filled quantity");
    }
    {
        Rig rig{with_query(nominal(), Query::UNSUPPORTED)};
        const auto request = rig.approve(acked());
        check(request && !rig.sandbox().submit(*request), "unsupported: accepted");
        rig.set_time(5 * ms);
        check(rig.sandbox().query_order(d::OrderId{9000}) ==
                      o::OrderQueryAnswer{QS::UNAVAILABLE, at(5 * ms), std::nullopt,
                                          d::Quantity{0}} &&
                  rig.sandbox().counters().queries_unsupported == 1u,
              "unsupported: UNAVAILABLE");
    }
    {
        Rig rig{with_query(nominal(), Query::LAGGING, 10 * ms)};
        const auto request = rig.approve(acked());
        rig.set_time(1 * ms);
        check(request && !rig.sandbox().submit(*request), "lagging: accepted at 1 ms");
        rig.set_time(11 * ms - 1);
        check(rig.sandbox().query_order(d::OrderId{9000}) ==
                      o::OrderQueryAnswer{QS::NOT_FOUND, at(11 * ms - 1), std::nullopt,
                                          d::Quantity{0}} &&
                  rig.sandbox().counters().queries_not_visible == 1u,
              "lagging: NOT_FOUND at -1 ns of the lag");
        rig.set_time(11 * ms);
        check(rig.sandbox().query_order(d::OrderId{9000}) ==
                  o::OrderQueryAnswer{QS::FOUND, at(11 * ms), S::ACKNOWLEDGED, d::Quantity{0}},
              "lagging: FOUND once visible");
    }
}

void test_refusals_and_retries()
{
    Rig rig{nominal()};
    auto& sandbox = rig.sandbox();
    check(sandbox.script_order(d::OrderId{0}, acked()) == E::UNKNOWN_ORDER,
          "script: invalid ID refused");
    const auto unscripted = rig.approve(std::nullopt);
    check(unscripted && sandbox.submit(*unscripted) == E::SCRIPT_MISSING,
          "submit: no script, nothing accepted");
    check(!sandbox.script_order(d::OrderId{9000}, acked()), "script: late script accepted");
    check(sandbox.script_order(d::OrderId{9000}, acked()) == E::SCRIPT_DUPLICATE,
          "script: duplicate refused");

    // A script the matcher refuses: reported at submit, nothing accepted,
    // the same refusal on retry.
    auto malformed = acked();
    malformed.on_submit = {sig(1 * ms, T::ACK).lagged(d::Duration{1 * ms})};  // Not adversarial.
    const auto bad = rig.approve(malformed);
    check(bad && sandbox.submit(*bad) == E::SCRIPT_MALFORMED &&
              sandbox.submit(*bad) == E::SCRIPT_MALFORMED &&
              sandbox.counters().submits_accepted == 0u && !rig.venue_order(9001),
          "submit: malformed script refused, nothing accepted");

    // A submit refused while disconnected can be retried.
    check(!sandbox.disconnect(), "disconnected");
    check(unscripted && sandbox.submit(*unscripted) == E::VENUE_UNREACHABLE,
          "submit: refused while disconnected");
    check(!sandbox.reconnect(), "reconnected");
    check(unscripted && !sandbox.submit(*unscripted), "submit: the retry is accepted");
    check(unscripted && sandbox.submit(*unscripted) == E::DUPLICATE_CLIENT_ORDER_ID,
          "submit: never twice");
    check(sandbox.script_order(d::OrderId{9000}, acked()) == E::SCRIPT_DUPLICATE,
          "script: refused after the submit");
    check(sandbox.request_cancel(d::OrderId{4242}) == E::UNKNOWN_ORDER,
          "cancel: unknown order refused");

    // A retry that would need the REJECT script instead is refused.
    {
        Rig limited{with_rate(nominal(), Rate::REJECT_ORDER, 1u, sec)};
        auto& s = limited.sandbox();
        const auto r1 = limited.approve(acked());
        const auto r2 = limited.approve(acked());
        check(r1 && r2 && !s.disconnect() && s.submit(*r1) == E::VENUE_UNREACHABLE &&
                  !s.reconnect() && !s.submit(*r2),
              "retry: first refused while down, second accepted");
        check(r1 && s.submit(*r1) == E::SCRIPT_DUPLICATE,
              "retry: refused when the rate-limit decision changed");
    }

    // The matcher's latch passes through.
    {
        Rig late{nominal()};
        const auto r1 = late.approve(acked());
        const auto r2 = late.approve(acked());
        late.set_time(5 * ms);
        check(r1 && !late.sandbox().submit(*r1), "latch: accepted at 5 ms");
        late.set_time(4 * ms);
        check(r2 && late.sandbox().submit(*r2) == E::CLOCK_REGRESSION,
              "latch: clock regression reported");
        late.set_time(6 * ms);
        check(!late.sandbox().advance_to(at(6 * ms)).has_value() &&
                  late.sandbox().advance_to(at(6 * ms)).error() == E::ADAPTER_FAILED,
              "latch: every later call fails");
    }
}

// ---------------------------------------------------------------------------
// Every combination of the fixture flags, end to end
// ---------------------------------------------------------------------------

// The scenario's outcome: CLEAN (still PAPER, nothing unresolved, the engine
// matches the venue), FAILED_CLOSED (the trading state left PAPER or an order
// is unresolved), or DETECTED (still PAPER and resolved, but reconciliation
// finds a mismatch). A divergence that is none of these is a failure.
enum class Outcome : std::uint8_t { CLEAN = 0, FAILED_CLOSED = 1, DETECTED = 2 };

struct RunResult {
    Outcome outcome;
    std::vector<std::pair<S, std::int64_t>> orders;  // Engine state and fill, by order.
    std::vector<std::int64_t> venue_filled;          // Venue fill, by order (0 if absent).
    o::EngineCounters engine;
    sb::XtsCounters sandbox;
    State trading;
    Status third_send;
    std::optional<o::OrderCallError> cancel_result;

    friend bool operator==(const RunResult&, const RunResult&) = default;
};

constexpr std::int64_t cancel_at = 60 * ms;
constexpr std::int64_t horizon = 400 * ms;

// Order A fills (with a redelivered partial fill), order B is cancelled at
// 60 ms, order C is the third submit (over a rate limit of two actions per
// second).
RunResult run_scenario(const sb::XtsFixture& fixture)
{
    Rig rig{fixture};
    const std::uint64_t a_id = rig.place(filled_with_redelivery());
    const std::uint64_t b_id = rig.place(acked());
    const auto [c_id, c_status] = rig.send(acked());
    std::optional<o::OrderCallError> cancel_result;
    for (std::int64_t t = 1 * ms; t <= horizon; t += ms) {
        (void)rig.poll_at(t);
        if (t == cancel_at) {
            cancel_result = rig.engine().request_cancel(d::OrderId{b_id});
        }
    }
    RunResult out{Outcome::CLEAN,
                  {},
                  {},
                  rig.engine().counters(),
                  rig.sandbox().counters(),
                  rig.trading_state(),
                  c_status,
                  cancel_result};
    for (const std::uint64_t id : {a_id, b_id, c_id}) {
        out.orders.emplace_back(rig.state(id), rig.filled(id));
        const auto venue = rig.venue_order(id);
        out.venue_filled.push_back(venue ? venue->filled.value() : 0);
    }
    const bool matched = is_match(rig.compare());
    const bool failed_closed =
        rig.trading_state() != State::PAPER || rig.engine().unresolved_count() != 0u;
    out.outcome =
        failed_closed ? Outcome::FAILED_CLOSED : (matched ? Outcome::CLEAN : Outcome::DETECTED);

    // Engine health: no internal, clock, or journal failure in any combination.
    check(rig.engine().available(), "matrix: the engine stays available");
    // Nothing over-counted: the engine never holds more than the venue filled.
    for (std::size_t k = 0; k < out.orders.size(); ++k) {
        check(out.orders[k].second <= out.venue_filled[k] && out.orders[k].second <= order_qty,
              "matrix: order " + std::to_string(k) + " never over-counted");
    }
    // Nothing sent twice: one send attempt per order, never more.
    check(out.sandbox.submits_accepted + out.sandbox.submits_refused_by_rate_limit == 3u,
          "matrix: each order sent at most once");
    // Clean means the engine agrees with the venue order by order.
    if (out.outcome == Outcome::CLEAN) {
        for (std::size_t k = 0; k < out.orders.size(); ++k) {
            check(out.orders[k].second == out.venue_filled[k],
                  "matrix: clean outcome agrees with the venue");
        }
    }
    return out;
}

void test_flag_matrix()
{
    const std::int64_t latencies[] = {0, 5 * ms,
                                      30 * ms};  // Within, within, beyond the send window.
    const Rate rates[] = {Rate::NONE, Rate::REFUSE_CALL, Rate::REJECT_ORDER};
    const Fill fills[] = {Fill::PER_FILL, Fill::PER_ORDER, Fill::ABSENT};
    const std::pair<Query, std::int64_t> queries[] = {{Query::AUTHORITATIVE, 0},
                                                      {Query::UNSUPPORTED, 0},
                                                      {Query::LAGGING, 30 * ms},
                                                      {Query::LAGGING, 80 * ms}};
    const Cancel cancels[] = {Cancel::CONFIRM, Cancel::REJECT, Cancel::SILENT};
    std::map<Outcome, std::size_t> histogram;
    std::size_t combinations = 0;
    for (const std::int64_t latency : latencies) {
        for (const Rate rate : rates) {
            for (const Fill fill_mode : fills) {
                for (const auto& [query, lag] : queries) {
                    for (const Cancel cancel : cancels) {
                        auto f = with_latency(nominal(), latency);
                        if (rate != Rate::NONE) {
                            f = with_rate(f, rate, 2u, sec);
                        }
                        f = with_cancel(with_query(with_fill_ids(f, fill_mode), query, lag),
                                        cancel);
                        const std::string tag = "matrix [" + std::to_string(latency / ms) +
                                                " ms, " + std::string{sb::to_string(rate)} + ", " +
                                                std::string{sb::to_string(fill_mode)} + ", " +
                                                std::string{sb::to_string(query)} + " " +
                                                std::to_string(lag / ms) + " ms, " +
                                                std::string{sb::to_string(cancel)} + "]: ";
                        check(!sb::check_fixture(f).has_value(), tag + "fixture valid");
                        const RunResult first = run_scenario(f);
                        const RunResult second = run_scenario(f);
                        check(first == second, tag + "deterministic");
                        ++combinations;
                        ++histogram[first.outcome];
                        const bool fast = latency < send_window;

                        // Missing fill identifiers always fail closed.
                        if (fill_mode == Fill::ABSENT) {
                            check(first.outcome == Outcome::FAILED_CLOSED &&
                                      first.engine.fills_without_id > 0u &&
                                      first.orders[0].second == 0,
                                  tag + "fills without an identifier are never applied");
                        }
                        // A non-unique identifier never passes clean (finding F1), and
                        // since ADR-0003 Addendum 2 it is never silently dropped either:
                        // A's second fill reuses the identifier with other terms, so it
                        // is a conflict and fails closed with A unresolved.
                        if (fill_mode == Fill::PER_ORDER) {
                            check(first.outcome == Outcome::FAILED_CLOSED &&
                                      first.engine.fill_id_conflicts > 0u &&
                                      first.orders[0].first == S::RECONCILIATION_REQUIRED &&
                                      first.orders[0].second < 10,
                                  tag + "a reused identifier is a conflict and fails closed");
                        }
                        // Responses later than the send window fail closed.
                        if (!fast) {
                            check(first.outcome == Outcome::FAILED_CLOSED &&
                                      first.engine.send_timeouts > 0u,
                                  tag + "late responses fail closed");
                        }
                        // The rate limit hits the third submit and the cancel.
                        if (rate == Rate::REFUSE_CALL) {
                            check(first.third_send == Status::NOT_SENT &&
                                      first.sandbox.submits_refused_by_rate_limit == 1u &&
                                      first.orders[2].first == S::RISK_APPROVED,
                                  tag + "third submit refused, not sent, never re-sent");
                        }
                        if (rate == Rate::REJECT_ORDER) {
                            check(first.third_send == Status::SENT &&
                                      first.sandbox.orders_rejected_by_rate_limit == 1u,
                                  tag + "third order rejected by the venue");
                            if (fast) {
                                check(first.orders[2].first == S::REJECTED,
                                      tag + "third order REJECTED");
                            }
                        }
                        // Without fill identifiers trading halts at A's first fill,
                        // and with a reused identifier at A's second (ADR-0003
                        // Addendum 2); the kill switch's cancels of the working
                        // orders (A and B) are refused by the limit too (TPLAT-068).
                        if (rate != Rate::NONE && fast) {
                            check(first.cancel_result == o::OrderCallError::PORT_REFUSED &&
                                      first.sandbox.cancels_refused_by_rate_limit ==
                                          (fill_mode == Fill::PER_FILL ? 1u : 3u),
                                  tag + "cancel over the limit refused and reported");
                        }
                        // The first halt sends the kill switch's cancels to every
                        // working order (TPLAT-068): B and C. A is already unresolved
                        // after a reused identifier, so it takes no cancel. Each of
                        // those cancels is lost or rejected as well.
                        const std::uint64_t swept_timeouts = 2u;
                        // A silent cancel times out and fails closed.
                        if (cancel == Cancel::SILENT && rate == Rate::NONE && fast) {
                            check(first.outcome == Outcome::FAILED_CLOSED &&
                                      first.engine.cancel_timeouts == swept_timeouts,
                                  tag + "a lost cancel answer fails closed");
                        }
                        // A rejected cancel of a working order (finding F3, TPLAT-080):
                        // once the cancel window has passed without a fill, the
                        // engine queries the venue, which still holds the order
                        // working, and the order goes back to working instead of
                        // timing out. A lagging query answers in time when its lag
                        // is under 60 ms (B's own cancel is checked at 85 ms, so it
                        // is answered for every lag). Without a usable answer the
                        // cancel still times out and fails closed.
                        const bool answered = query != Query::UNSUPPORTED &&
                                              (lag < cancel_at || fill_mode == Fill::PER_FILL);
                        if (cancel == Cancel::REJECT && rate == Rate::NONE && fast) {
                            check(first.engine.cancel_reject_checks ==
                                      first.engine.cancel_timeouts +
                                          first.engine.cancel_rejects_resolved,
                                  tag + "each rejected-cancel check ends exactly once");
                            if (!answered) {
                                check(first.outcome == Outcome::FAILED_CLOSED &&
                                          first.engine.cancel_timeouts == swept_timeouts &&
                                          first.engine.cancel_rejects_resolved == 0u,
                                      tag + "a rejected cancel without an answer fails closed");
                            } else if (fill_mode == Fill::PER_FILL) {
                                check(first.outcome == Outcome::CLEAN &&
                                          first.engine.cancel_timeouts == 0u &&
                                          first.engine.cancel_rejects_resolved == 1u &&
                                          first.orders[1].first == S::ACKNOWLEDGED &&
                                          first.trading == State::PAPER,
                                      tag + "a rejected cancel is found working, no halt (F3)");
                            } else {
                                check(first.engine.cancel_timeouts == 0u &&
                                          first.engine.cancel_rejects_resolved == swept_timeouts,
                                      tag + "the halt's rejected cancels are found working (F3)");
                            }
                        }
                        // Without unique fill identifiers the halt comes first: its
                        // cancels take B and C, so B is no longer cancellable at
                        // 60 ms (TPLAT-068). If that cancel was rejected and B was
                        // found working by then (TPLAT-080), B is cancellable
                        // again; the simulated venue refuses a second cancel of
                        // the same order, so it stays CANCEL_REQUESTED.
                        if (fill_mode != Fill::PER_FILL && rate == Rate::NONE && fast) {
                            const bool working_again = cancel == Cancel::REJECT && answered;
                            check(first.cancel_result ==
                                          (working_again ? o::OrderCallError::PORT_REFUSED
                                                         : o::OrderCallError::NOT_CANCELLABLE) &&
                                      first.engine.cancels_sent == 2u &&
                                      (!working_again ||
                                       first.orders[1].first == S::CANCEL_REQUESTED),
                                  tag + "the kill switch cancels the working orders at the halt");
                        }
                        // With the other flags nominal, the run is clean for every
                        // query position.
                        if (fast && rate == Rate::NONE && fill_mode == Fill::PER_FILL &&
                            cancel == Cancel::CONFIRM) {
                            check(first.outcome == Outcome::CLEAN &&
                                      first.orders[0] ==
                                          std::pair<S, std::int64_t>{S::FILLED, 10} &&
                                      first.engine.duplicates_suppressed == 1u &&
                                      first.orders[1].first == S::CANCELLED &&
                                      first.orders[2].first == S::ACKNOWLEDGED &&
                                      first.trading == State::PAPER,
                                  tag + "nominal run is clean");
                        }
                    }
                }
            }
        }
    }
    check(combinations == 324u, "matrix: every combination run");
    check(histogram[Outcome::CLEAN] > 0u && histogram[Outcome::FAILED_CLOSED] > 0u &&
              histogram[Outcome::DETECTED] > 0u,
          "matrix: every outcome class occurs");
    std::printf("xts_sandbox_test: matrix %zu combinations: %zu clean, %zu failed closed, %zu "
                "detected by reconciliation\n",
                combinations, histogram[Outcome::CLEAN], histogram[Outcome::FAILED_CLOSED],
                histogram[Outcome::DETECTED]);
}

// ---------------------------------------------------------------------------
// Findings the flags expose (each documented in the TPLAT-054 handoff)
// ---------------------------------------------------------------------------

// F1 (Q05, Q07): if the venue's fill identifier is per order, the order's
// second genuine fill carries a seen identifier. Before ADR-0003 Addendum 2
// de-duplication dropped it silently (the engine held 4 of 10 and stayed in
// PAPER; only reconciliation noticed). Now the de-duplication memory keeps
// each identifier's terms: the redelivered first fill (same terms) is still
// suppressed, but the second fill (other terms) is a CONFLICT. It is not
// applied, the order is unresolved, and trading fails closed at once.
void test_finding_non_unique_fill_id()
{
    Rig rig{with_fill_ids(nominal(), Fill::PER_ORDER)};
    const std::uint64_t id = rig.place(filled_with_redelivery());
    rig.poll_through(1 * ms, 20 * ms);
    const auto venue = rig.venue_order(id);
    // The halt's kill-switch cancel reaches the venue after A's last fill; the
    // nominal CONFIRM script confirms it, so the venue shows A CANCELLED with
    // all 10 filled (a sandbox simplification; see the TPLAT-069 handoff).
    check(rig.state(id) == S::RECONCILIATION_REQUIRED && rig.filled(id) == 4 && venue &&
              venue->state == S::CANCELLED && venue->filled.value() == 10,
          "F1: the engine holds 4 of the venue's 10 and marks the order unresolved");
    check(rig.engine().counters().duplicates_suppressed == 1u &&
              rig.engine().counters().fill_id_conflicts == 1u &&
              rig.engine().unresolved_count() == 1u,
          "F1: the redelivery is suppressed; the reused identifier is a conflict, not a duplicate");
    check(rig.trading_state() == State::HALTED &&
              rig.engine().triggers() ==
                  std::vector<d::FailClosedCause>{d::FailClosedCause::INVALID_ORDER_TRANSITION},
          "F1: the engine fails closed at the conflict (HALTED), before any reconciliation");
    check(!is_match(rig.reconcile()) && rig.trading_state() != State::PAPER,
          "F1: reconciliation also detects it and trading stays out of PAPER");
}

// The send timeout's halt goes through the kill switch (TPLAT-068), which
// cancels the unknown order at once. A venue that allows one action per
// second refuses that cancel, so the order stays working there: the findings
// below keep their scenario.
sb::XtsFixture refusing_cancels(const sb::XtsFixture& f)
{
    return with_rate(f, Rate::REFUSE_CALL, 1u, sec);
}

// After a send timeout the halt's cancel reaches the venue (TPLAT-068): the
// venue cancels the order and its confirmation finds the engine in
// SUBMITTED_UNKNOWN (an invalid transition), so the order goes to
// RECONCILIATION_REQUIRED, and reconciliation settles it cancelled.
void check_swept_unknown_order(Rig& rig, std::uint64_t id, const std::string& tag)
{
    const auto venue = rig.venue_order(id);
    const auto& counters = rig.engine().counters();
    check(rig.kill().is_active() && rig.trading_state() == State::HALTED,
          tag + "the send timeout set the latch and halted trading");
    check(venue && venue->state == S::CANCELLED && counters.send_timeouts == 1u &&
              counters.invalid_transitions == 1u && rig.state(id) == S::RECONCILIATION_REQUIRED,
          tag + "the halt's cancel reached the venue; the confirmation was not expected");
    const auto out = rig.external();
    std::size_t applied = 0;
    if (out) {
        for (const rc::OrderResolution& p : rc::plan_resolutions(rig.internal(), *out, rig.now())) {
            check(!rig.engine().apply_authoritative(p.client_order_id, p.input).has_value(),
                  tag + "resolution accepted");
            ++applied;
        }
    }
    check(applied == 1u && rig.state(id) == S::CANCELLED && is_match(rig.compare()),
          tag + "reconciliation settles it cancelled");
}

// F2 (Q06): a venue whose query lags the order's arrival answers NOT_FOUND for
// an order it holds. Early answers (before not_found_window) are unusable;
// with a lag shorter than the window the order is found working. With a lag
// longer than the window the engine applies the NOT_FOUND, which sends the
// order to RECONCILIATION_REQUIRED (fail closed, never "not sent"), and
// reconciliation settles it working. Either way trading has already halted on
// the send timeout (SUBMITTED_UNKNOWN). The venue refuses the halt's cancel
// (refusing_cancels); with a venue that takes it, see
// check_swept_unknown_order.
void test_finding_query_lag()
{
    for (const std::int64_t lag : {30 * ms, 80 * ms}) {
        const std::string tag = "F2 lag " + std::to_string(lag / ms) + " ms: ";
        {
            Rig swept{with_query(nominal(), Query::LAGGING, lag)};
            const std::uint64_t id =
                swept.place(script_of({sig(1 * ms, T::ACK)}, ad::SubmitFate::RESPONSES_LOST));
            swept.poll_through(1 * ms, 200 * ms);
            check_swept_unknown_order(swept, id, tag + "swept: ");
        }
        Rig rig{refusing_cancels(with_query(nominal(), Query::LAGGING, lag))};
        const std::uint64_t id =
            rig.place(script_of({sig(1 * ms, T::ACK)}, ad::SubmitFate::RESPONSES_LOST));
        rig.poll_through(1 * ms, 200 * ms);
        const auto venue = rig.venue_order(id);
        const auto& counters = rig.engine().counters();
        check(rig.sandbox().counters().cancels_refused_by_rate_limit == 1u,
              tag + "the halt's cancel was refused by the limit");
        check(venue && venue->state == S::ACKNOWLEDGED, tag + "the venue holds it working");
        check(rig.trading_state() == State::HALTED, tag + "send timeout halted trading");
        if (lag < not_found_window) {
            check(rig.state(id) == S::ACKNOWLEDGED && counters.query_answers_unusable == 1u &&
                      counters.query_answers_applied == 1u && is_match(rig.compare()),
                  tag + "one early NOT_FOUND unused, then found working; engine and venue agree");
            continue;
        }
        check(rig.state(id) == S::RECONCILIATION_REQUIRED &&
                  counters.query_answers_unusable == 3u && counters.query_answers_applied == 1u &&
                  rig.sandbox().counters().queries_not_visible == 4u,
              tag + "three early NOT_FOUND unused, the fourth applied: RECONCILIATION_REQUIRED");
        const auto out = rig.external();
        std::size_t applied = 0;
        if (out) {
            for (const rc::OrderResolution& p :
                 rc::plan_resolutions(rig.internal(), *out, rig.now())) {
                check(!rig.engine().apply_authoritative(p.client_order_id, p.input).has_value(),
                      tag + "resolution accepted");
                ++applied;
            }
        }
        check(applied == 1u && rig.state(id) == S::ACKNOWLEDGED && is_match(rig.compare()),
              tag + "reconciliation settles it working");
    }
}

// F3 (Q08), closed by TPLAT-080: orchestration still applies every
// CANCEL_REJECTED as CANCEL_REJECTED_FILLED ("rejected because already
// filled") and waits in CANCEL_PENDING for the fill. Before TPLAT-080 a
// rejected cancel of a still-working order timed out and halted trading.
// Now, once cancel_window has passed without a fill, the engine queries the
// venue: the order is still working, so it goes back to ACKNOWLEDGED, with
// no CANCEL_TIMEOUT and no halt. Without a usable answer the timeout still
// applies (test_flag_matrix, query UNSUPPORTED).
void test_finding_cancel_reject()
{
    Rig rig{with_cancel(nominal(), Cancel::REJECT)};
    const std::uint64_t id = rig.place(acked());
    rig.poll_through(1 * ms, 5 * ms);
    check(!rig.engine().request_cancel(d::OrderId{id}).has_value(), "F3: cancel sent");
    (void)rig.poll_at(5 * ms);
    const d::OrderStateMachine* m = rig.machine(id);
    check(m != nullptr && m->state() == S::CANCEL_PENDING && m->cancel_rejected_as_filled(),
          "F3: the rejection is read as already filled");
    (void)rig.poll_at(5 * ms + cancel_window - 1);
    check(rig.state(id) == S::CANCEL_PENDING, "F3: still pending at -1 ns of the cancel window");
    (void)rig.poll_at(5 * ms + cancel_window);
    const auto venue = rig.venue_order(id);
    check(rig.state(id) == S::ACKNOWLEDGED && rig.trading_state() == State::PAPER && venue &&
              venue->state == S::ACKNOWLEDGED && rig.engine().counters().cancel_timeouts == 0u &&
              rig.engine().counters().cancel_rejects_resolved == 1u,
          "F3: the query finds the order working: ACKNOWLEDGED, no timeout, no halt");
    check(rig.engine().unresolved_count() == 0u && is_match(rig.compare()),
          "F3: nothing unresolved; the engine agrees with the venue");
}

// Q06 UNSUPPORTED: an order whose outcome is unknown cannot be resolved by
// query; it goes to RECONCILIATION_REQUIRED and is settled by
// reconciliation. The venue refuses the halt's cancel (refusing_cancels);
// with a venue that takes it, see check_swept_unknown_order.
void test_unsupported_query_resolution()
{
    {
        Rig swept{with_query(nominal(), Query::UNSUPPORTED)};
        const std::uint64_t id =
            swept.place(script_of({sig(1 * ms, T::ACK)}, ad::SubmitFate::RESPONSES_LOST));
        swept.poll_through(1 * ms, 100 * ms);
        check_swept_unknown_order(swept, id, "unsupported query, swept: ");
    }
    Rig rig{refusing_cancels(with_query(nominal(), Query::UNSUPPORTED))};
    const std::uint64_t id =
        rig.place(script_of({sig(1 * ms, T::ACK)}, ad::SubmitFate::RESPONSES_LOST));
    rig.poll_through(1 * ms, 100 * ms);
    check(rig.sandbox().counters().cancels_refused_by_rate_limit == 1u,
          "unsupported query: the halt's cancel was refused by the limit");
    check(rig.state(id) == S::RECONCILIATION_REQUIRED &&
              rig.engine().counters().query_answers_unusable == max_attempts &&
              rig.trading_state() == State::HALTED,
          "unsupported query: unknown order to RECONCILIATION_REQUIRED, trading halted");
    const auto out = rig.external();
    std::size_t applied = 0;
    if (out) {
        for (const rc::OrderResolution& p : rc::plan_resolutions(rig.internal(), *out, rig.now())) {
            check(!rig.engine().apply_authoritative(p.client_order_id, p.input).has_value(),
                  "unsupported query: resolution accepted");
            ++applied;
        }
    }
    check(applied == 1u && rig.state(id) == S::ACKNOWLEDGED && is_match(rig.compare()),
          "unsupported query: reconciliation settles it working");
}

// ---------------------------------------------------------------------------
// Kill-switch trips under the cancel and rate-limit flags
// ---------------------------------------------------------------------------

void test_kill_switch_trips()
{
    for (const Cancel mode : {Cancel::CONFIRM, Cancel::REJECT, Cancel::SILENT}) {
        const std::string tag = "trip, cancel " + std::string{sb::to_string(mode)} + ": ";
        Rig rig{with_cancel(nominal(), mode)};
        const std::uint64_t a_id = rig.place(acked());
        const std::uint64_t b_id = rig.place(acked());
        rig.poll_through(1 * ms, 5 * ms);
        const ks::ActivationReport report =
            rig.kill().activate_by_operator(operator_id, "xts trip", rig.trading());
        check(report.cancels.sent == 2u && report.cancels.failures.empty(),
              tag + "both cancels sent");
        rig.engine().apply_cancel_summary(report.cancels);
        rig.poll_through(6 * ms, 100 * ms);
        const auto va = rig.venue_order(a_id);
        switch (mode) {
        case Cancel::CONFIRM:
            check(rig.state(a_id) == S::CANCELLED && rig.state(b_id) == S::CANCELLED,
                  tag + "both cancelled");
            break;
        case Cancel::REJECT: {
            // TPLAT-080: found working, back to ACKNOWLEDGED, and the kill
            // switch may send both cancels again (the simulated venue refuses
            // a second cancel of an order).
            check(rig.state(a_id) == S::ACKNOWLEDGED && rig.state(b_id) == S::ACKNOWLEDGED && va &&
                      va->state == S::ACKNOWLEDGED &&
                      rig.engine().counters().cancel_timeouts == 0u &&
                      rig.kill().cancels_sent_count() == 0u,
                  tag + "cancel rejected: found working at the venue (finding F3, TPLAT-080)");
            const auto again = rig.engine().request_kill_switch_cancels();
            check(again && again->sent == 0u && again->failures.size() == 2u &&
                      again->failures[0].error == E::DUPLICATE_CANCEL,
                  tag + "cancel rejected: the kill switch sends both cancels again");
            break;
        }
        case Cancel::SILENT:
            check(rig.engine().counters().cancel_timeouts == 2u &&
                      rig.state(a_id) != S::CANCELLED && va && va->state == S::CANCELLED,
                  tag + "cancel answers lost: timed out, not assumed cancelled");
            break;
        }
        check(rig.trading_state() != State::PAPER, tag + "trading left PAPER");
    }
    // A venue rate limit refuses the kill switch's cancels: they are reported
    // as failures, not dropped, and are sent once the window has passed.
    Rig rig{with_rate(nominal(), Rate::REFUSE_CALL, 2u, 100 * ms)};
    const std::uint64_t a_id = rig.place(acked());
    const std::uint64_t b_id = rig.place(acked());
    rig.poll_through(1 * ms, 5 * ms);
    const ks::ActivationReport report =
        rig.kill().activate_by_operator(operator_id, "xts trip", rig.trading());
    check(report.cancels.sent == 0u && report.cancels.failures.size() == 2u &&
              report.cancels.failures[0].error == E::VENUE_UNREACHABLE &&
              report.cancels.failures[1].error == E::VENUE_UNREACHABLE,
          "trip, rate limited: both cancels refused and reported");
    rig.engine().apply_cancel_summary(report.cancels);
    check(rig.trading_state() != State::PAPER, "trip, rate limited: trading left PAPER");
    rig.set_time(100 * ms);
    const ks::CancelSummary retry = rig.kill().request_cancels();
    check(retry.sent == 2u && retry.failures.empty(),
          "trip, rate limited: resent after the window");
    rig.engine().apply_cancel_summary(retry);
    rig.poll_through(100 * ms, 120 * ms);
    check(rig.state(a_id) == S::CANCELLED && rig.state(b_id) == S::CANCELLED,
          "trip, rate limited: both cancelled after the retry");
}

// ---------------------------------------------------------------------------
// Source scans (ADR-0003 D13, D14): no network, host names, endpoint paths,
// or credential-shaped strings; no ambient time, I/O, threads, randomness, or
// assert; only the allowed includes
// ---------------------------------------------------------------------------

constexpr std::string_view banned_tokens[] = {
    // Ambient time.
    "system_clock", "steady_clock", "high_resolution_clock", "utc_clock", "file_clock", "<chrono>",
    "<ctime>", "<time.h>", "std::time(", "timespec_get", "gettimeofday", "clock_gettime",
    "GetSystemTime", "GetTickCount", "QueryPerformanceCounter", "SystemClock",
    // File I/O and environment.
    "<windows.h>", "<fstream>", "<iostream>", "<cstdio>", "<stdio.h>", "<filesystem>", "<io.h>",
    "<unistd.h>", "fopen", "CreateFile", "getenv", "printf", "std::cout",
    // Network (D13, D14).
    "<winsock", "<ws2", "<sys/socket.h>", "<netinet", "<netdb.h>", "WSAStartup", "socket(",
    "getaddrinfo", "gethostbyname", "WinHttp", "InternetOpen", "curl_", "<curl",
    // Threads and randomness.
    "<thread>", "std::thread", "std::jthread", "<mutex>", "<atomic>", "<future>", "std::async",
    "CreateThread", "_beginthread", "<condition_variable>", "<random>", "rand(", "random_device",
    "mt19937",
    // Debug-only checks.
    "<cassert>", "assert(",
    // No other component, no request creation.
    "ExecutionRequestIssuer", "ExecutionIssuanceKey", "::issue(", "trading_platform::rms",
    "trading_platform/rms/", "trading_platform/kill_switch/", "trading_platform/reconciliation/",
    "trading_platform/replay/", "trading_platform/observability/", "trading_platform/shadow/",
    "trading_platform/audit/journal", "OperatorConsole"};

// Words that only appear around network transports or credentials (D14),
// matched ignoring case.
constexpr std::string_view banned_words[] = {
    "http",   "websocket",     "socket.io",    "endpoint",    "hostname", "password",
    "passwd", "secret",        "apikey",       "api_key",     "appkey",   "app_key",
    "bearer", "authorization", "access_token", "accesstoken", "userid",   "user_id",
    "login",  "credential",    "totp"};

std::string lower(std::string_view text)
{
    std::string out{text};
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// The string literals of a source text (escape sequences kept as written).
std::vector<std::string> string_literals(const std::string& text)
{
    std::vector<std::string> out;
    bool in_line_comment = false;
    bool in_block_comment = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : '\0';
        if (in_line_comment) {
            in_line_comment = c != '\n';
            continue;
        }
        if (in_block_comment) {
            if (c == '*' && next == '/') {
                in_block_comment = false;
                ++i;
            }
            continue;
        }
        if (c == '/' && next == '/') {
            in_line_comment = true;
            continue;
        }
        if (c == '/' && next == '*') {
            in_block_comment = true;
            continue;
        }
        if (c == '\'') {
            i += (next == '\\') ? 3 : 2;  // A character literal.
            continue;
        }
        if (c != '"') {
            continue;
        }
        std::string literal;
        for (++i; i < text.size() && text[i] != '"'; ++i) {
            if (text[i] == '\\' && i + 1 < text.size()) {
                literal.push_back(text[i++]);
            }
            literal.push_back(text[i]);
        }
        out.push_back(literal);
    }
    return out;
}

// A literal that could carry a URL, host name, endpoint path, or credential
// assignment: anything beyond letters, digits, spaces, '-', '_', ',', '(', ')'.
bool suspicious_literal(std::string_view literal)
{
    for (const char c : literal) {
        const bool plain = std::isalnum(static_cast<unsigned char>(c)) != 0 || c == ' ' ||
                           c == '-' || c == '_' || c == ',' || c == '(' || c == ')';
        if (!plain) {
            return true;
        }
    }
    return false;
}

std::vector<std::string> findings_in(const std::string& text)
{
    std::vector<std::string> found;
    for (const std::string_view token : banned_tokens) {
        if (text.find(token) != std::string::npos) {
            found.emplace_back(token);
        }
    }
    const std::string folded = lower(text);
    for (const std::string_view word : banned_words) {
        if (folded.find(word) != std::string::npos) {
            found.emplace_back(word);
        }
    }
    if (text.find("://") != std::string::npos) {
        found.emplace_back("://");
    }
    for (const std::string& literal : string_literals(text)) {
        if (suspicious_literal(literal)) {
            found.push_back("literal \"" + literal + "\"");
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
        if (it->is_regular_file() && (ext == ".hpp" || ext == ".cpp" || ext == ".txt")) {
            files.push_back(it->path());
        }
    }
    check(!ec, "directory scanned without error: " + dir.string());
    return files;
}

void test_source_scan(const std::filesystem::path& root)
{
    std::vector<std::filesystem::path> files;
    for (const auto& dir :
         {root / "include" / "trading_platform" / "sandbox", root / "src" / "xts_sandbox"}) {
        for (const auto& f : sources_under(dir)) {
            files.push_back(f);
        }
    }
    check(files.size() == 3u, "scan: sandbox header, source, and CMakeLists");
    for (const auto& file : files) {
        const std::string text = read_text(file);
        for (const std::string& finding : findings_in(text)) {
            check(false, "scan: '" + finding + "' in " + file.string());
        }
        std::istringstream lines{text};
        std::string line;
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.rfind("#include <trading_platform/", 0) == 0) {
                const bool allowed =
                    line.rfind("#include <trading_platform/domain/", 0) == 0 ||
                    line == "#include <trading_platform/execution/execution_port.hpp>" ||
                    line == "#include <trading_platform/adapters/simulated_matcher.hpp>" ||
                    line == "#include <trading_platform/orchestration/orchestration.hpp>" ||
                    line == "#include <trading_platform/sandbox/synthetic_xts_v2.hpp>";
                check(allowed, "scan: allowed include in " + file.string() + ": " + line);
            } else if (line.rfind("#include \"", 0) == 0) {
                check(false, "scan: no quoted include in " + file.string() + ": " + line);
            }
        }
    }
    // The CMake target links only the allowed components and no network
    // library (the dependency checker enforces the same on the build graph).
    const std::string cmake = lower(read_text(root / "src" / "xts_sandbox" / "CMakeLists.txt"));
    for (const std::string_view lib : {"ws2_32", "wsock32", "winhttp", "wininet", "curl", "httpapi",
                                       "websocket", "kill_switch", "rms", "replay"}) {
        check(cmake.find(std::string{"        "} + std::string{lib} + "\n") == std::string::npos,
              "scan: xts_sandbox does not link " + std::string{lib});
    }
    // Nothing in production includes the sandbox header (only tests use it),
    // except the TPLAT-064 composition root (include/.../runner and
    // src/platform_runner; Gate 0 ruling C3), its PAPER venue; its own test
    // scans it.
    std::size_t scanned = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        for (const auto& file : sources_under(dir)) {
            const auto parent = file.parent_path().filename();
            if (parent == "sandbox" || parent == "xts_sandbox" || parent == "runner" ||
                parent == "platform_runner") {
                continue;
            }
            ++scanned;
            check(read_text(file).find("trading_platform/sandbox/") == std::string::npos,
                  "scan: no sandbox include in " + file.string());
        }
    }
    check(scanned > 30u, "scan: production sources scanned for sandbox includes (" +
                             std::to_string(scanned) + ")");

    // Positive and negative controls.
    check(
        !findings_in(read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp")).empty(),
        "scan: detects file I/O (positive control)");
    check(!findings_in("auto u = \"wss" + std::string{"://"} + "feed.example.com/stream\";\n")
               .empty(),
          "scan: detects a URL (positive control)");
    check(!findings_in("const char* h = \"orders.example.com\";\n").empty(),
          "scan: detects a host name literal (positive control)");
    check(!findings_in("const char* p = \"/v2/orders\";\n").empty(),
          "scan: detects an endpoint path literal (positive control)");
    check(!findings_in("std::string AppKey_from_config;\n").empty(),
          "scan: detects a credential-shaped name (positive control)");
    check(!findings_in("#include <winsock2.h>\n").empty(),
          "scan: detects a network header (positive control)");
    check(
        findings_in("// a \"comment: with/punctuation\"\nconst char* x = \"XTS-TRD-\";\n").empty(),
        "scan: ignores comments and plain literals (negative control)");
    check(string_literals("a(\"x\\\"y\", 'q', \"z\");") == std::vector<std::string>{"x\\\"y", "z"},
          "scan: string literal extraction (control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: xts_sandbox_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_fixture_checks();
    test_citations(root);
    test_fill_ids();
    test_latency();
    test_rate_limits();
    test_cancel_modes();
    test_query_modes();
    test_refusals_and_retries();
    test_flag_matrix();
    test_finding_non_unique_fill_id();
    test_finding_query_lag();
    test_finding_cancel_reject();
    test_unsupported_query_resolution();
    test_kill_switch_trips();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("xts_sandbox_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
