// Unit and scenario tests for the execution port and the simulated matcher
// (TPLAT-023): scripted ack, fill, partial-fill, reject, cancel, cancel-reject,
// expiry, and send-unknown scenarios fed through domain::OrderStateMachine;
// cancel/fill races; delivery order and determinism (event and digest
// compare); fill-bound, price, expiry, clock, and identity negative controls;
// and source scans.
// Self-contained and offline; no external test framework.
//
// Usage: sim_matcher_test <repository root>
// The repository root is used only to scan the execution port and simulated
// matcher sources. All requests and scripts are synthetic and built in
// memory; the test writes no files. Checks are runtime code and are
// unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/adapters/simulated_matcher.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/order_state_machine.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/execution/execution_port.hpp>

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
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace ad = trading_platform::adapters;
namespace au = trading_platform::audit;
namespace d = trading_platform::domain;
namespace ex = trading_platform::execution;

// Test stand-in for the RMS issuer, the only class allowed to create an
// ExecutionIssuanceKey (same pattern as domain_contracts_test). This test does
// not link rms, so the real definition is not part of the program.
namespace trading_platform::rms {

class ExecutionRequestIssuer {
  public:
    // The latch epoch defaults to 1; the real issuer takes RMS's input.
    static d::Result<d::ExecutionRequest> issue(d::ContractHeader header,
                                                d::OrderId client_order_id,
                                                const d::RiskDecision& decision, d::Timestamp now,
                                                d::KillSwitchEpoch epoch = d::KillSwitchEpoch{1})
    {
        return d::ExecutionRequest::issue(d::ExecutionIssuanceKey{}, std::move(header),
                                          client_order_id, decision, epoch, now);
    }
};

}  // namespace trading_platform::rms

namespace {

using trading_platform::rms::ExecutionRequestIssuer;
using E = ex::ExecutionError;
using T = d::OrderEventType;
using S = d::OrderState;
using TE = d::OrderTransitionEvent;
using Events = std::vector<d::OrderEvent>;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Reported numeric values never move.
static_assert(static_cast<int>(E::REQUEST_EXPIRED) == 0);
static_assert(static_cast<int>(E::CLOCK_REGRESSION) == 4);
static_assert(static_cast<int>(E::ADAPTER_FAILED) == 5);
static_assert(static_cast<int>(E::SCRIPT_MISSING) == 9);
static_assert(static_cast<int>(E::FILL_PRICE_INVALID) == 15);
static_assert(ex::execution_error_count == 17);
static_assert(ex::to_string(E::FILL_EXCEEDS_QUANTITY) == "FILL_EXCEEDS_QUANTITY");
static_assert(ad::order_event_encoding_version == 1);

constexpr bool execution_errors_named()
{
    for (int v = 0; v < ex::execution_error_count; ++v) {
        if (ex::to_string(static_cast<E>(v)) == "INVALID") {
            return false;
        }
    }
    return ex::to_string(static_cast<E>(ex::execution_error_count)) == "INVALID";
}
static_assert(execution_errors_named());

// The port is abstract and the matcher implements it; every port call and
// every matcher entry point is noexcept (failures are values).
static_assert(std::is_abstract_v<ex::ExecutionPort>);
static_assert(std::is_base_of_v<ex::ExecutionPort, ad::SimulatedMatcher>);
static_assert(noexcept(
    std::declval<ex::ExecutionPort&>().submit(std::declval<const d::ExecutionRequest&>())));
static_assert(noexcept(std::declval<ex::ExecutionPort&>().request_cancel(d::OrderId{1})));
static_assert(noexcept(std::declval<ex::ExecutionPort&>().advance_to(d::Timestamp{0})));
static_assert(noexcept(std::declval<ad::SimulatedMatcher&>().step()));
static_assert(noexcept(std::declval<ad::SimulatedMatcher&>().script_order(
    d::OrderId{1}, std::declval<ad::OrderScript>())));
static_assert(noexcept(std::declval<const ad::SimulatedMatcher&>().digest()));
// No construction without the factory.
static_assert(!std::is_default_constructible_v<ad::SimulatedMatcher>);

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

void expect_batch_error(const ex::EventBatch& got, E want, std::string_view what)
{
    const bool ok = !got.has_value() && got.error() == want;
    check(ok, std::string{what} + ": expected " + std::string{ex::to_string(want)} + ", got " +
                  (got.has_value() ? std::to_string(got.events().size()) + " event(s)"
                                   : std::string{ex::to_string(got.error())}));
}

// ---------------------------------------------------------------------------
// Fixtures (synthetic data only)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_ns = 1'700'000'000'000'000'000;
constexpr std::int64_t expiry_offset = 1'000'000;
constexpr std::int64_t limit_units = 1'000'000;  // 100.0000
constexpr std::int64_t fill_units = 995'000;     // 99.5000

d::Timestamp t_at(std::int64_t offset) { return d::Timestamp{base_ns + offset}; }

d::Duration after(std::int64_t nanoseconds) { return d::Duration{nanoseconds}; }

d::Price px(std::int64_t units) { return d::Price::from_units(units); }

d::ContractHeader contract_header(std::uint64_t n, d::Timestamp when)
{
    return d::ContractHeader::create(d::ContractId{n}, d::ProducerId{7}, d::SequenceNumber{n}, when)
        .value();
}

d::OrderTerms order_terms(d::Side side, std::int64_t quantity, d::OrderType type,
                          std::optional<d::Price> limit)
{
    return d::OrderTerms::create(d::InstrumentId{101}, d::StrategyId{5}, side,
                                 d::Quantity{quantity}, type, limit, d::TimeInForce::DAY)
        .value();
}

d::OrderTerms buy_limit(std::int64_t quantity = 100)
{
    return order_terms(d::Side::BUY, quantity, d::OrderType::LIMIT, px(limit_units));
}

d::ConfigRecord config_record()
{
    d::Sha256Digest::Bytes bytes{};
    bytes[0] = 0x5a;
    return d::ConfigRecord{d::ConfigVersion::create("sim-test-v1").value(), d::Sha256Digest{bytes}};
}

// An approved request decided at `decided` and valid until `expires`.
d::ExecutionRequest make_request(std::uint64_t order_id, const d::OrderTerms& terms,
                                 d::Timestamp decided = t_at(0),
                                 d::Timestamp expires = t_at(expiry_offset))
{
    const auto intent = d::OrderIntent::create(contract_header(order_id * 10 + 1, decided),
                                               d::IntentId{order_id}, terms)
                            .value();
    const auto decision = d::RiskDecision::approve(contract_header(order_id * 10 + 2, decided),
                                                   d::RiskDecisionId{order_id}, intent,
                                                   config_record(), decided, expires)
                              .value();
    return ExecutionRequestIssuer::issue(contract_header(order_id * 10 + 3, decided),
                                         d::OrderId{order_id}, decision, decided)
        .value();
}

constexpr ad::SimulatedMatcherIdentity default_identity{d::ProducerId{900}, d::ContractId{50'000},
                                                        d::SequenceNumber{1}};

ad::ScriptedEvent sig(std::int64_t delay, T type)
{
    return ad::ScriptedEvent::signal(after(delay), type);
}

ad::ScriptedEvent fill(std::int64_t delay, T type, std::int64_t quantity,
                       std::int64_t price = fill_units)
{
    return ad::ScriptedEvent::fill(after(delay), type, d::Quantity{quantity}, px(price));
}

ad::OrderScript script_of(std::vector<ad::ScriptedEvent> on_submit,
                          std::optional<std::vector<ad::ScriptedEvent>> on_cancel = std::nullopt)
{
    return ad::OrderScript{std::move(on_submit), std::move(on_cancel)};
}

// The order state machine input for a venue event (the orchestration mapping,
// TPLAT-030). CANCEL_REJECTED is the "rejected, already filled" event: it is
// the only cancel rejection the order state machine defines.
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
    // Unreachable for defined values; an undefined value is malformed.
    return d::OrderInput{static_cast<TE>(255), when, std::nullopt, std::nullopt, std::nullopt};
}

// Every order state reached by any scenario (all 14 must be covered).
std::set<S> g_visited;

// ---------------------------------------------------------------------------
// Driver: matcher + order state machines, as orchestration would wire them
// ---------------------------------------------------------------------------

class Driver {
  public:
    explicit Driver(ad::SimulatedMatcherIdentity identity = default_identity)
        : clock_{t_at(0)}, matcher_{ad::SimulatedMatcher::create(clock_, identity)}
    {
        check(matcher_.has_value(), "matcher created");
    }
    Driver(const Driver&) = delete;
    Driver& operator=(const Driver&) = delete;

    d::ManualClock& clock() { return clock_; }
    ad::SimulatedMatcher& matcher() { return *matcher_; }
    const Events& events() const { return events_; }

    // RMS approval: the order enters INTENT_RECEIVED, then RISK_APPROVED.
    void approve(std::uint64_t id, const d::OrderTerms& terms)
    {
        auto machine = d::OrderStateMachine::create(d::OrderId{id}, terms, clock_.peek()).value();
        g_visited.insert(machine.state());
        machines_.emplace(id, std::move(machine));
        apply(id, d::OrderInput::signal(TE::RMS_APPROVE, clock_.peek()));
    }

    // Hands the request to the adapter. Accepted: SEND_ACCEPTED. Expired:
    // APPROVAL_EXPIRED (RISK_APPROVED to RMS_REJECTED).
    std::optional<E> submit(const d::ExecutionRequest& request)
    {
        const std::uint64_t id = request.client_order_id().value();
        const auto error = matcher_->submit(request);
        if (!error) {
            apply(id, d::OrderInput::signal(TE::SEND_ACCEPTED, clock_.peek()));
        } else if (*error == E::REQUEST_EXPIRED) {
            apply(id, d::OrderInput::signal(TE::APPROVAL_EXPIRED, clock_.peek()));
        }
        return error;
    }

    // CANCEL_APPROVED, the cancel to the adapter, then CANCEL_SENT.
    std::optional<E> cancel(std::uint64_t id)
    {
        apply(id, d::OrderInput::signal(TE::CANCEL_APPROVED, clock_.peek()));
        const auto error = matcher_->request_cancel(d::OrderId{id});
        if (!error) {
            apply(id, d::OrderInput::signal(TE::CANCEL_SENT, clock_.peek()));
        }
        return error;
    }

    // Sets the clock, steps the matcher, and applies every returned event.
    bool advance(std::int64_t offset)
    {
        clock_.set_time(t_at(offset));
        const ex::EventBatch batch = matcher_->step();
        if (!batch.has_value()) {
            return false;
        }
        for (const d::OrderEvent& e : batch.events()) {
            events_.push_back(e);
            apply(e.client_order_id().value(), to_input(e));
        }
        return true;
    }

    const d::OrderStateMachine& machine(std::uint64_t id) const { return machines_.at(id); }
    const std::vector<S>& trail(std::uint64_t id) const { return trails_.at(id); }
    const std::vector<d::OrderTransition>& transitions(std::uint64_t id) const
    {
        return transitions_.at(id);
    }

  private:
    void apply(std::uint64_t id, const d::OrderInput& input)
    {
        const auto found = machines_.find(id);
        check(found != machines_.end(), "event for a known order " + std::to_string(id));
        if (found == machines_.end()) {
            return;
        }
        const d::OrderTransition tr = found->second.apply(input);
        g_visited.insert(tr.to);
        trails_[id].push_back(tr.to);
        transitions_[id].push_back(tr);
    }

    d::ManualClock clock_;
    std::optional<ad::SimulatedMatcher> matcher_;
    std::map<std::uint64_t, d::OrderStateMachine> machines_;
    std::map<std::uint64_t, std::vector<S>> trails_;
    std::map<std::uint64_t, std::vector<d::OrderTransition>> transitions_;
    Events events_;
};

std::string state_list(const std::vector<S>& states)
{
    std::string s;
    for (const S st : states) {
        s += (s.empty() ? "" : ",");
        s += d::to_string(st);
    }
    return s;
}

// Checks the envelope rules for a sequence of returned events.
void check_envelopes(const Events& events, const ad::SimulatedMatcherIdentity& identity,
                     std::string_view what)
{
    const std::string w{what};
    for (std::size_t i = 0; i < events.size(); ++i) {
        const d::OrderEvent& e = events[i];
        check(e.header().id().value() == identity.first_event_id.value() + i,
              w + ": event IDs are consecutive");
        check(e.header().sequence().value() == identity.first_sequence.value() + i,
              w + ": sequence numbers are consecutive");
        check(e.header().producer() == identity.producer, w + ": producer is the matcher's");
        check(e.header().produced_at() == e.event_time(), w + ": produced_at is the event time");
        if (i > 0) {
            check(!(e.event_time() < events[i - 1].event_time()),
                  w + ": event times never decrease");
        }
        if (e.type() == T::SEND_UNKNOWN) {
            check(!e.external_order_id().has_value(), w + ": SEND_UNKNOWN has no external ID");
        } else {
            check(e.external_order_id().has_value() &&
                      e.external_order_id()->view().substr(0, 4) == "SIM-",
                  w + ": external order ID is SIM-<n>");
        }
    }
}

// ---------------------------------------------------------------------------
// Scripted scenarios through the order state machine
// ---------------------------------------------------------------------------

struct Scenario {
    std::string_view name;
    d::OrderTerms terms;
    ad::OrderScript script;
    std::optional<std::int64_t> cancel_at;
    std::vector<std::pair<T, std::int64_t>> expected_events;  // (type, time offset)
    std::vector<S> expected_trail;                            // after RMS_APPROVE
    std::int64_t expected_filled;
    d::TransitionOutcome last_outcome;
    std::optional<d::InvalidTransitionReason> last_reason;
};

constexpr std::int64_t horizon = 60;

std::vector<Scenario> scenarios()
{
    using O = d::TransitionOutcome;
    using R = d::InvalidTransitionReason;
    const auto sell_market = order_terms(d::Side::SELL, 50, d::OrderType::MARKET, std::nullopt);
    std::vector<Scenario> v;
    v.push_back({"ack then full fill",
                 buy_limit(),
                 script_of({sig(10, T::ACK), fill(20, T::FULL_FILL, 100)}),
                 std::nullopt,
                 {{T::ACK, 10}, {T::FULL_FILL, 20}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::FILLED},
                 100,
                 O::APPLIED,
                 std::nullopt});
    v.push_back({"immediate full fill (before ack)",
                 buy_limit(),
                 script_of({fill(5, T::FULL_FILL, 100)}),
                 std::nullopt,
                 {{T::FULL_FILL, 5}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::FILLED},
                 100,
                 O::APPLIED,
                 std::nullopt});
    v.push_back({"partial fill sequence",
                 buy_limit(),
                 script_of({sig(10, T::ACK), fill(20, T::PARTIAL_FILL, 30),
                            fill(30, T::PARTIAL_FILL, 30), fill(40, T::FULL_FILL, 40)}),
                 std::nullopt,
                 {{T::ACK, 10}, {T::PARTIAL_FILL, 20}, {T::PARTIAL_FILL, 30}, {T::FULL_FILL, 40}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::PARTIALLY_FILLED,
                  S::PARTIALLY_FILLED, S::FILLED},
                 100,
                 O::APPLIED,
                 std::nullopt});
    v.push_back(
        {"partial fill sequence, market sell",
         sell_market,
         script_of({sig(10, T::ACK), fill(20, T::PARTIAL_FILL, 20, 1'010'000),
                    fill(25, T::FULL_FILL, 30, 1'020'000)}),
         std::nullopt,
         {{T::ACK, 10}, {T::PARTIAL_FILL, 20}, {T::FULL_FILL, 25}},
         {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::PARTIALLY_FILLED, S::FILLED},
         50,
         O::APPLIED,
         std::nullopt});
    v.push_back({"venue reject",
                 buy_limit(),
                 script_of({sig(10, T::REJECT)}),
                 std::nullopt,
                 {{T::REJECT, 10}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::REJECTED},
                 0,
                 O::APPLIED,
                 std::nullopt});
    v.push_back({"cancel confirmed",
                 buy_limit(),
                 script_of({sig(10, T::ACK)}, std::vector{sig(10, T::CANCEL_CONFIRMED)}),
                 15,
                 {{T::ACK, 10}, {T::CANCEL_CONFIRMED, 25}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::CANCEL_REQUESTED,
                  S::CANCEL_PENDING, S::CANCELLED},
                 0,
                 O::APPLIED,
                 std::nullopt});
    v.push_back({"cancel rejected as filled, then the fill",
                 buy_limit(),
                 script_of({sig(10, T::ACK), fill(40, T::FULL_FILL, 100)},
                           std::vector{sig(10, T::CANCEL_REJECTED)}),
                 15,
                 {{T::ACK, 10}, {T::CANCEL_REJECTED, 25}, {T::FULL_FILL, 40}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::CANCEL_REQUESTED,
                  S::CANCEL_PENDING, S::CANCEL_PENDING, S::FILLED},
                 100,
                 O::APPLIED,
                 std::nullopt});
    v.push_back({"expiry of the remainder",
                 buy_limit(),
                 script_of({sig(10, T::ACK), fill(20, T::PARTIAL_FILL, 40), sig(30, T::EXPIRY)}),
                 std::nullopt,
                 {{T::ACK, 10}, {T::PARTIAL_FILL, 20}, {T::EXPIRY, 30}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::PARTIALLY_FILLED,
                  S::EXPIRED},
                 40,
                 O::APPLIED,
                 std::nullopt});
    v.push_back({"send outcome unknown",
                 buy_limit(),
                 script_of({sig(10, T::SEND_UNKNOWN)}),
                 std::nullopt,
                 {{T::SEND_UNKNOWN, 10}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::SUBMITTED_UNKNOWN},
                 0,
                 O::APPLIED,
                 std::nullopt});
    v.push_back({"unsolicited cancel",
                 buy_limit(),
                 script_of({sig(10, T::ACK), sig(20, T::CANCEL_CONFIRMED)}),
                 std::nullopt,
                 {{T::ACK, 10}, {T::CANCEL_CONFIRMED, 20}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::CANCELLED},
                 0,
                 O::APPLIED,
                 std::nullopt});
    v.push_back({"race: partial fill while cancel pending",
                 buy_limit(),
                 script_of({sig(10, T::ACK), fill(20, T::PARTIAL_FILL, 30)},
                           std::vector{sig(15, T::CANCEL_CONFIRMED)}),
                 15,
                 {{T::ACK, 10}, {T::PARTIAL_FILL, 20}, {T::CANCEL_CONFIRMED, 30}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::CANCEL_REQUESTED,
                  S::CANCEL_PENDING, S::CANCEL_PENDING, S::CANCELLED},
                 30,
                 O::APPLIED,
                 std::nullopt});
    v.push_back({"race: final fill while cancel pending, then late cancel reject",
                 buy_limit(),
                 script_of({sig(10, T::ACK), fill(20, T::FULL_FILL, 100)},
                           std::vector{sig(15, T::CANCEL_REJECTED)}),
                 15,
                 {{T::ACK, 10}, {T::FULL_FILL, 20}, {T::CANCEL_REJECTED, 30}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::CANCEL_REQUESTED,
                  S::CANCEL_PENDING, S::FILLED, S::RECONCILIATION_REQUIRED},
                 100,
                 O::INVALID,
                 R::NOT_IN_TABLE});
    v.push_back({"race: fill after cancel confirmed",
                 buy_limit(),
                 script_of({sig(10, T::ACK), fill(40, T::PARTIAL_FILL, 30)},
                           std::vector{sig(10, T::CANCEL_CONFIRMED)}),
                 15,
                 {{T::ACK, 10}, {T::CANCEL_CONFIRMED, 25}, {T::PARTIAL_FILL, 40}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::CANCEL_REQUESTED,
                  S::CANCEL_PENDING, S::CANCELLED, S::RECONCILIATION_REQUIRED},
                 30,
                 O::LATE_FILL_ANOMALY,
                 std::nullopt});
    v.push_back({"race: cancel confirmed after cancel rejected as filled",
                 buy_limit(),
                 script_of({sig(10, T::ACK)},
                           std::vector{sig(5, T::CANCEL_REJECTED), sig(10, T::CANCEL_CONFIRMED)}),
                 15,
                 {{T::ACK, 10}, {T::CANCEL_REJECTED, 20}, {T::CANCEL_CONFIRMED, 25}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::CANCEL_REQUESTED,
                  S::CANCEL_PENDING, S::CANCEL_PENDING, S::RECONCILIATION_REQUIRED},
                 0,
                 O::INVALID,
                 R::CONTRADICTS_CANCEL_REJECT});
    v.push_back({"race: fill after venue reject",
                 buy_limit(),
                 script_of({sig(10, T::REJECT), fill(20, T::PARTIAL_FILL, 30)}),
                 std::nullopt,
                 {{T::REJECT, 10}, {T::PARTIAL_FILL, 20}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::REJECTED, S::RECONCILIATION_REQUIRED},
                 30,
                 O::LATE_FILL_ANOMALY,
                 std::nullopt});
    v.push_back({"race: fill after expiry",
                 buy_limit(),
                 script_of({sig(10, T::ACK), sig(20, T::EXPIRY), fill(30, T::PARTIAL_FILL, 10)}),
                 std::nullopt,
                 {{T::ACK, 10}, {T::EXPIRY, 20}, {T::PARTIAL_FILL, 30}},
                 {S::RISK_APPROVED, S::SUBMISSION_PENDING, S::ACKNOWLEDGED, S::EXPIRED,
                  S::RECONCILIATION_REQUIRED},
                 10,
                 O::LATE_FILL_ANOMALY,
                 std::nullopt});
    return v;
}

// Runs one scenario on a fresh matcher: approve and submit at 0, then step
// every nanosecond to the horizon, sending the cancel (if any) after the step
// at its time.
void run_scenario(const Scenario& sc)
{
    const std::string name{sc.name};
    constexpr std::uint64_t id = 1;
    Driver drv;
    expect_accepted(drv.matcher().script_order(d::OrderId{id}, sc.script), name + ": script");
    drv.approve(id, sc.terms);
    expect_accepted(drv.submit(make_request(id, sc.terms)), name + ": submit");
    check(drv.matcher().events_returned() == 0, name + ": submit returns no events");
    bool stepped = true;
    for (std::int64_t off = 0; off <= horizon; ++off) {
        stepped = drv.advance(off) && stepped;
        if (sc.cancel_at && *sc.cancel_at == off) {
            expect_accepted(drv.cancel(id), name + ": cancel");
        }
    }
    check(stepped, name + ": every step succeeded");

    const Events& events = drv.events();
    bool match = events.size() == sc.expected_events.size();
    for (std::size_t i = 0; match && i < events.size(); ++i) {
        match = events[i].type() == sc.expected_events[i].first &&
                events[i].event_time() == t_at(sc.expected_events[i].second);
    }
    check(match, name + ": scripted events delivered in order at their times");
    for (const d::OrderEvent& e : events) {
        check(e.client_order_id() == d::OrderId{id}, name + ": event for the order");
        if (e.external_order_id()) {
            check(e.external_order_id()->view() == "SIM-1", name + ": external ID SIM-1");
        }
    }
    check_envelopes(events, default_identity, name);
    check(drv.trail(id) == sc.expected_trail, name + ": state trail " + state_list(drv.trail(id)) +
                                                  " expected " + state_list(sc.expected_trail));
    check(drv.machine(id).cumulative_filled() == d::Quantity{sc.expected_filled},
          name + ": cumulative filled quantity");
    const d::OrderTransition& last = drv.transitions(id).back();
    check(last.outcome == sc.last_outcome && last.invalid_reason == sc.last_reason,
          name + ": last transition outcome " + std::string{d::to_string(last.outcome)});
    check(drv.matcher().events_pending() == 0, name + ": nothing left pending");
    check(drv.matcher().events_returned() == events.size(), name + ": returned count");
    check(!drv.matcher().failed(), name + ": matcher not failed");
    const auto recomputed = ad::event_sequence_digest(events);
    check(recomputed.has_value() && drv.matcher().digest() == recomputed,
          name + ": digest equals the independent recompute");
}

void test_scenarios()
{
    for (const Scenario& sc : scenarios()) {
        run_scenario(sc);
    }
}

// An expired request is refused with no event; the order is RMS_REJECTED.
void test_expired_request()
{
    constexpr std::uint64_t id = 1;
    const auto terms = buy_limit();
    const auto request = make_request(id, terms, t_at(0), t_at(100));

    // At the expiry instant: refused (now must be strictly before expiry).
    Driver drv;
    expect_accepted(drv.matcher().script_order(d::OrderId{id}, script_of({sig(0, T::ACK)})),
                    "expired: script");
    drv.approve(id, terms);
    drv.clock().set_time(t_at(100));
    expect_error(drv.submit(request), E::REQUEST_EXPIRED, "expired: submit at expiry");
    check(drv.trail(id) == std::vector<S>{S::RISK_APPROVED, S::RMS_REJECTED},
          "expired: order RMS_REJECTED via APPROVAL_EXPIRED");
    check(drv.advance(1'000) && drv.events().empty() && drv.matcher().events_pending() == 0,
          "expired: no events ever");
    check(!drv.matcher().failed(), "expired: refusal does not latch");
    expect_error(drv.matcher().request_cancel(d::OrderId{id}), E::UNKNOWN_ORDER,
                 "expired: order was not accepted");
    check(drv.matcher().digest() == au::sha256(std::string_view{}),
          "expired: digest is that of no events");

    // Later than the expiry: refused.
    Driver late;
    expect_accepted(late.matcher().script_order(d::OrderId{id}, script_of({sig(0, T::ACK)})),
                    "expired late: script");
    late.clock().set_time(t_at(5'000));
    expect_error(late.matcher().submit(request), E::REQUEST_EXPIRED, "expired: submit after");

    // One nanosecond before the expiry: accepted.
    Driver edge;
    expect_accepted(edge.matcher().script_order(d::OrderId{id}, script_of({sig(0, T::ACK)})),
                    "edge: script");
    edge.approve(id, terms);
    edge.clock().set_time(t_at(99));
    expect_accepted(edge.submit(request), "edge: submit just before expiry");
    check(edge.advance(99) && edge.events().size() == 1, "edge: ack delivered");
}

// Every order state is reached by the scenarios above.
void test_state_coverage()
{
    for (const S st : d::all_order_states) {
        check(g_visited.contains(st),
              "state reached by a scenario: " + std::string{d::to_string(st)});
    }
    check(g_visited.size() == d::all_order_states.size(), "all 14 order states reached");
}

// ---------------------------------------------------------------------------
// Delivery order and determinism
// ---------------------------------------------------------------------------

struct RunOutput {
    Events events;
    std::optional<d::Sha256Digest> digest;
};

// All scenarios on one matcher (order i + 1 each), submitted at 0 in table
// order. `fine`: step every nanosecond; otherwise only at the cancel times
// and at the horizon.
RunOutput run_all(bool fine, ad::SimulatedMatcherIdentity identity = default_identity,
                  std::optional<std::pair<std::size_t, std::int64_t>> reprice = std::nullopt)
{
    const std::vector<Scenario> all = scenarios();
    Driver drv{identity};
    for (std::size_t i = 0; i < all.size(); ++i) {
        const std::uint64_t id = i + 1;
        ad::OrderScript script = all[i].script;
        if (reprice && reprice->first == i) {
            for (ad::ScriptedEvent& e : script.on_submit) {
                if (d::is_fill(e.type)) {
                    e.fill_price = px(reprice->second);
                    break;
                }
            }
        }
        expect_accepted(drv.matcher().script_order(d::OrderId{id}, script), "all: script");
        drv.approve(id, all[i].terms);
        expect_accepted(drv.submit(make_request(id, all[i].terms)), "all: submit");
    }
    std::set<std::int64_t> stops{horizon};
    for (const Scenario& sc : all) {
        if (sc.cancel_at) {
            stops.insert(*sc.cancel_at);
        }
    }
    for (std::int64_t off = 0; off <= horizon; ++off) {
        if (fine || stops.contains(off)) {
            check(drv.advance(off), "all: step");
        }
        for (std::size_t i = 0; i < all.size(); ++i) {
            if (all[i].cancel_at && *all[i].cancel_at == off) {
                expect_accepted(drv.cancel(i + 1), "all: cancel");
            }
        }
    }
    check(drv.matcher().events_pending() == 0, "all: nothing pending");
    // Each order ends as in its own scenario.
    for (std::size_t i = 0; i < all.size(); ++i) {
        check(drv.trail(i + 1) == all[i].expected_trail,
              "all: order " + std::to_string(i + 1) + " trail matches its scenario");
    }
    return RunOutput{drv.events(), drv.matcher().digest()};
}

void test_determinism()
{
    const RunOutput first = run_all(true);
    const RunOutput repeat = run_all(true);
    check(first.events == repeat.events, "determinism: identical event sequences");
    check(first.digest.has_value() && first.digest == repeat.digest,
          "determinism: identical digests");
    const auto recomputed = ad::event_sequence_digest(first.events);
    check(recomputed == first.digest, "determinism: digest equals the independent recompute");
    check_envelopes(first.events, default_identity, "determinism");

    std::size_t expected_count = 0;
    for (const Scenario& sc : scenarios()) {
        expected_count += sc.expected_events.size();
    }
    check(first.events.size() == expected_count, "determinism: every scripted event delivered");

    // Stepping granularity does not change the output.
    const RunOutput coarse = run_all(false);
    check(coarse.events == first.events, "determinism: coarse stepping gives the same events");
    check(coarse.digest == first.digest, "determinism: coarse stepping gives the same digest");

    // Any change of input changes the digest.
    const RunOutput repriced = run_all(true, default_identity, std::pair{std::size_t{2}, 990'000});
    check(repriced.digest != first.digest, "determinism: a changed fill price changes the digest");
    const ad::SimulatedMatcherIdentity other{d::ProducerId{901}, d::ContractId{50'000},
                                             d::SequenceNumber{1}};
    const RunOutput reidentified = run_all(true, other);
    check(reidentified.digest != first.digest, "determinism: a changed producer changes it");
    check(reidentified.events.size() == first.events.size(), "determinism: same count");
}

// Ties: event time, then action sequence (submits and cancels in the order
// accepted), then script index.
void test_tie_breaking()
{
    Driver drv;
    const auto terms = buy_limit();
    // Order 2 is scripted first but submitted second: submission order wins.
    expect_accepted(
        drv.matcher().script_order(
            d::OrderId{2}, script_of({sig(10, T::ACK)}, std::vector{sig(0, T::CANCEL_CONFIRMED)})),
        "tie: script 2");
    expect_accepted(drv.matcher().script_order(
                        d::OrderId{1}, script_of({sig(10, T::ACK), fill(10, T::PARTIAL_FILL, 5),
                                                  fill(10, T::PARTIAL_FILL, 6)})),
                    "tie: script 1");
    drv.approve(1, terms);
    drv.approve(2, terms);
    expect_accepted(drv.submit(make_request(1, terms)), "tie: submit 1");
    expect_accepted(drv.submit(make_request(2, terms)), "tie: submit 2");
    check(drv.advance(10), "tie: step to 10");
    // Cancel of order 2 at 10 with zero delay: due at 10, after everything
    // already scheduled for 10.
    expect_accepted(drv.cancel(2), "tie: cancel 2 at 10");
    check(drv.advance(10), "tie: step again at 10");

    const Events& ev = drv.events();
    const std::vector<std::pair<std::uint64_t, T>> expected{{1, T::ACK},
                                                            {1, T::PARTIAL_FILL},
                                                            {1, T::PARTIAL_FILL},
                                                            {2, T::ACK},
                                                            {2, T::CANCEL_CONFIRMED}};
    bool match = ev.size() == expected.size();
    for (std::size_t i = 0; match && i < ev.size(); ++i) {
        match = ev[i].client_order_id().value() == expected[i].first &&
                ev[i].type() == expected[i].second && ev[i].event_time() == t_at(10);
    }
    check(match, "tie: delivery order is (time, action, index)");
    check(ev.size() == 5 && ev[1].fill_quantity() == d::Quantity{5} &&
              ev[2].fill_quantity() == d::Quantity{6},
          "tie: script index order within one action");
    check(ev.size() == 5 && ev[0].external_order_id()->view() == "SIM-1" &&
              ev[3].external_order_id()->view() == "SIM-2" &&
              ev[4].external_order_id()->view() == "SIM-2",
          "tie: external IDs follow the submit's action sequence");
    check(drv.machine(2).state() == S::CANCELLED, "tie: order 2 cancelled");
    check(drv.machine(1).cumulative_filled() == d::Quantity{11}, "tie: order 1 filled 11");
}

// Events are returned only by advance_to()/step(), and step() is
// advance_to(clock.now()).
void test_explicit_stepping()
{
    Driver drv;
    const auto terms = buy_limit();
    expect_accepted(drv.matcher().script_order(
                        d::OrderId{1}, script_of({sig(0, T::ACK), fill(30, T::FULL_FILL, 100)})),
                    "stepping: script");
    expect_accepted(drv.matcher().submit(make_request(1, terms)), "stepping: submit");
    check(drv.matcher().events_pending() == 2 && drv.matcher().events_returned() == 0,
          "stepping: scheduled, nothing returned by submit");

    ad::SimulatedMatcher& m = drv.matcher();
    const ex::EventBatch at0 = m.advance_to(t_at(0));
    check(at0.has_value() && at0.events().size() == 1 && at0.events()[0].type() == T::ACK,
          "stepping: zero-delay event due at the submit time");
    const ex::EventBatch at29 = m.advance_to(t_at(29));
    check(at29.has_value() && at29.events().empty(), "stepping: nothing due before 30");
    const ex::EventBatch again29 = m.advance_to(t_at(29));
    check(again29.has_value() && again29.events().empty(), "stepping: equal time is allowed");
    drv.clock().set_time(t_at(30));
    const ex::EventBatch stepped = m.step();
    check(stepped.has_value() && stepped.events().size() == 1 &&
              stepped.events()[0].type() == T::FULL_FILL,
          "stepping: step() reads the injected clock");
    check(m.latest_time() == t_at(30), "stepping: latest time recorded");
    check(m.events_returned() == 2 && m.events_pending() == 0, "stepping: counts");

    // Through the port interface.
    ex::ExecutionPort& port = m;
    const ex::EventBatch via_port = port.advance_to(t_at(40));
    check(via_port.has_value() && via_port.events().empty(), "stepping: via the port");
}

// Canonical encoding, rebuilt independently here.
void put_le(std::vector<std::uint8_t>& out, std::uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; ++i) {
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

void test_encoding()
{
    const auto header =
        d::ContractHeader::create(d::ContractId{0x0102030405060708u}, d::ProducerId{900},
                                  d::SequenceNumber{3}, d::Timestamp{-5})
            .value();
    const auto external = d::ExternalOrderId::create("SIM-7").value();
    const auto fill_event = d::OrderEvent::create(header, d::OrderId{42}, external, T::PARTIAL_FILL,
                                                  d::Quantity{30}, px(-995'000), d::Timestamp{-5})
                                .value();
    std::vector<std::uint8_t> want;
    put_le(want, 1, 1);
    put_le(want, 0x0102030405060708u, 8);
    put_le(want, 900, 8);
    put_le(want, 3, 8);
    put_le(want, static_cast<std::uint64_t>(std::int64_t{-5}), 8);
    put_le(want, 42, 8);
    put_le(want, 1, 1);
    put_le(want, 5, 1);
    for (const char c : std::string_view{"SIM-7"}) {
        want.push_back(static_cast<std::uint8_t>(c));
    }
    put_le(want, static_cast<std::uint64_t>(T::PARTIAL_FILL), 1);
    put_le(want, 30, 8);
    put_le(want, 1, 1);
    put_le(want, static_cast<std::uint64_t>(std::int64_t{-995'000}), 8);
    put_le(want, static_cast<std::uint64_t>(std::int64_t{-5}), 8);
    check(ad::encode_order_event(fill_event) == want, "encoding: fill event bytes");

    const auto unknown =
        d::OrderEvent::create(header, d::OrderId{42}, std::nullopt, T::SEND_UNKNOWN, d::Quantity{0},
                              std::nullopt, d::Timestamp{9})
            .value();
    std::vector<std::uint8_t> want2;
    put_le(want2, 1, 1);
    put_le(want2, 0x0102030405060708u, 8);
    put_le(want2, 900, 8);
    put_le(want2, 3, 8);
    put_le(want2, static_cast<std::uint64_t>(std::int64_t{-5}), 8);
    put_le(want2, 42, 8);
    put_le(want2, 0, 1);
    put_le(want2, static_cast<std::uint64_t>(T::SEND_UNKNOWN), 1);
    put_le(want2, 0, 8);
    put_le(want2, 0, 1);
    put_le(want2, 9, 8);
    check(ad::encode_order_event(unknown) == want2, "encoding: signal event bytes");

    // Digest: length-prefixed concatenation.
    std::vector<std::uint8_t> stream;
    for (const auto* bytes : {&want, &want2}) {
        put_le(stream, bytes->size(), 4);
        stream.insert(stream.end(), bytes->begin(), bytes->end());
    }
    const Events pair{fill_event, unknown};
    check(ad::event_sequence_digest(pair) == au::sha256(stream),
          "encoding: digest over length-prefixed events");
    const Events swapped{unknown, fill_event};
    check(ad::event_sequence_digest(swapped) != ad::event_sequence_digest(pair),
          "encoding: digest depends on order");
    check(ad::event_sequence_digest(Events{}) == au::sha256(std::string_view{}),
          "encoding: empty digest");
}

// ---------------------------------------------------------------------------
// Negative controls
// ---------------------------------------------------------------------------

struct SubmitCase {
    std::string_view name;
    d::OrderTerms terms;
    std::vector<ad::ScriptedEvent> on_submit;
    std::optional<E> expected;
};

// Fill bounds and prices, checked at submit against the request's terms.
void test_fill_bounds()
{
    constexpr std::int64_t i64_max = std::numeric_limits<std::int64_t>::max();
    const auto sell_limit = order_terms(d::Side::SELL, 100, d::OrderType::LIMIT, px(limit_units));
    const auto market = order_terms(d::Side::BUY, 100, d::OrderType::MARKET, std::nullopt);
    const auto huge = order_terms(d::Side::BUY, i64_max, d::OrderType::MARKET, std::nullopt);
    const std::vector<SubmitCase> cases{
        {"oversell: full fill beyond the quantity",
         buy_limit(),
         {fill(1, T::PARTIAL_FILL, 60), fill(2, T::FULL_FILL, 60)},
         E::FILL_EXCEEDS_QUANTITY},
        {"oversell: one partial beyond the quantity",
         buy_limit(),
         {fill(1, T::PARTIAL_FILL, 120)},
         E::FILL_EXCEEDS_QUANTITY},
        {"oversell: fill after the full fill",
         buy_limit(),
         {fill(1, T::FULL_FILL, 100), fill(2, T::PARTIAL_FILL, 1)},
         E::FILL_EXCEEDS_QUANTITY},
        {"oversell: cumulative overflow is checked",
         huge,
         {fill(1, T::PARTIAL_FILL, i64_max - 1), fill(2, T::PARTIAL_FILL, 5)},
         E::FILL_EXCEEDS_QUANTITY},
        {"partial fill that completes",
         buy_limit(),
         {fill(1, T::PARTIAL_FILL, 100)},
         E::FILL_TYPE_MISMATCH},
        {"full fill that does not complete",
         buy_limit(),
         {fill(1, T::FULL_FILL, 50)},
         E::FILL_TYPE_MISMATCH},
        {"buy limit: fill above the limit",
         buy_limit(),
         {fill(1, T::FULL_FILL, 100, limit_units + 1)},
         E::FILL_PRICE_INVALID},
        {"buy limit: fill at the limit",
         buy_limit(),
         {fill(1, T::FULL_FILL, 100, limit_units)},
         std::nullopt},
        {"sell limit: fill below the limit",
         sell_limit,
         {fill(1, T::FULL_FILL, 100, limit_units - 1)},
         E::FILL_PRICE_INVALID},
        {"sell limit: fill at the limit",
         sell_limit,
         {fill(1, T::FULL_FILL, 100, limit_units)},
         std::nullopt},
        {"sell limit: fill above the limit",
         sell_limit,
         {fill(1, T::FULL_FILL, 100, limit_units + 1)},
         std::nullopt},
        {"price band breach in a later fill",
         buy_limit(),
         {fill(1, T::PARTIAL_FILL, 10), fill(2, T::FULL_FILL, 90, limit_units + 10'000)},
         E::FILL_PRICE_INVALID},
        {"market: zero price", market, {fill(1, T::FULL_FILL, 100, 0)}, E::FILL_PRICE_INVALID},
        {"market: negative price", market, {fill(1, T::FULL_FILL, 100, -1)}, E::FILL_PRICE_INVALID},
        {"market: positive price", market, {fill(1, T::FULL_FILL, 100, 1)}, std::nullopt},
        {"large quantity fills exactly",
         huge,
         {fill(1, T::PARTIAL_FILL, i64_max - 1), fill(2, T::FULL_FILL, 1)},
         std::nullopt},
        {"no events at all", buy_limit(), {}, std::nullopt},
    };
    for (const SubmitCase& c : cases) {
        const std::string name{c.name};
        Driver drv;
        expect_accepted(drv.matcher().script_order(d::OrderId{1}, script_of(c.on_submit)),
                        name + ": script");
        const auto got = drv.matcher().submit(make_request(1, c.terms));
        check(got == c.expected,
              name + ": expected " +
                  (c.expected ? std::string{ex::to_string(*c.expected)} : std::string{"accepted"}) +
                  ", got " + describe(got));
        drv.clock().set_time(t_at(1'000));
        const ex::EventBatch batch = drv.matcher().step();
        if (c.expected) {
            check(batch.has_value() && batch.events().empty() &&
                      drv.matcher().events_pending() == 0,
                  name + ": refused order returns no events");
            check(!drv.matcher().failed(), name + ": refusal does not latch");
            expect_error(drv.matcher().request_cancel(d::OrderId{1}), E::UNKNOWN_ORDER,
                         name + ": refused order is not accepted");
            // The script is kept; a corrected request could not change it,
            // so resubmitting fails the same way.
            expect_error(drv.matcher().submit(make_request(1, c.terms)), *c.expected,
                         name + ": resubmit fails the same way");
        } else {
            check(batch.has_value() && batch.events().size() == c.on_submit.size(),
                  name + ": accepted order delivers its script");
        }
    }
}

void test_script_validation()
{
    const std::vector<std::pair<std::string_view, ad::OrderScript>> malformed{
        {"CANCEL_REJECTED on submit", script_of({sig(1, T::CANCEL_REJECTED)})},
        {"ACK on cancel", script_of({sig(1, T::ACK)}, std::vector{sig(1, T::ACK)})},
        {"fill on cancel", script_of({sig(1, T::ACK)}, std::vector{fill(1, T::PARTIAL_FILL, 1)})},
        {"EXPIRY on cancel", script_of({}, std::vector{sig(1, T::EXPIRY)})},
        {"negative delay", script_of({sig(-1, T::ACK)})},
        {"negative delay on cancel", script_of({}, std::vector{sig(-1, T::CANCEL_CONFIRMED)})},
        {"decreasing delays", script_of({sig(5, T::ACK), fill(4, T::FULL_FILL, 100)})},
        {"decreasing delays on cancel",
         script_of({}, std::vector{sig(5, T::CANCEL_REJECTED), sig(4, T::CANCEL_CONFIRMED)})},
        {"fill with zero quantity", script_of({fill(1, T::FULL_FILL, 0)})},
        {"fill with negative quantity", script_of({fill(1, T::PARTIAL_FILL, -1)})},
        {"fill without price",
         script_of({ad::ScriptedEvent{after(1), T::FULL_FILL, d::Quantity{100}, std::nullopt}})},
        {"signal with quantity",
         script_of({ad::ScriptedEvent{after(1), T::ACK, d::Quantity{1}, std::nullopt}})},
        {"signal with price",
         script_of({ad::ScriptedEvent{after(1), T::ACK, d::Quantity{0}, px(1)}})},
        {"undefined event kind", script_of({sig(1, static_cast<T>(8))})},
    };
    for (const auto& [name, script] : malformed) {
        Driver drv;
        expect_error(drv.matcher().script_order(d::OrderId{1}, script), E::SCRIPT_MALFORMED,
                     std::string{name});
        expect_error(drv.matcher().submit(make_request(1, buy_limit())), E::SCRIPT_MISSING,
                     std::string{name} + ": no script was stored");
    }

    // Equal delays are allowed; so is an empty cancel response.
    Driver ok;
    expect_accepted(ok.matcher().script_order(
                        d::OrderId{1}, script_of({sig(3, T::ACK), fill(3, T::PARTIAL_FILL, 1)},
                                                 std::vector<ad::ScriptedEvent>{})),
                    "equal delays and empty cancel response");

    Driver drv;
    expect_error(drv.matcher().script_order(d::OrderId{0}, script_of({})), E::UNKNOWN_ORDER,
                 "script for order ID 0");
    expect_accepted(drv.matcher().script_order(d::OrderId{1}, script_of({sig(1, T::ACK)})),
                    "script 1");
    expect_error(drv.matcher().script_order(d::OrderId{1}, script_of({})), E::SCRIPT_DUPLICATE,
                 "second script for the same order");
    expect_error(drv.matcher().submit(make_request(2, buy_limit())), E::SCRIPT_MISSING,
                 "submit without a script");
    expect_accepted(drv.matcher().submit(make_request(1, buy_limit())), "submit 1");
    expect_error(drv.matcher().submit(make_request(1, buy_limit())), E::DUPLICATE_CLIENT_ORDER_ID,
                 "second submit of the same client order ID");
    expect_error(drv.matcher().script_order(d::OrderId{1}, script_of({})), E::SCRIPT_DUPLICATE,
                 "script for a submitted order");
    check(!drv.matcher().failed(), "script errors do not latch");
}

void test_cancel_rules()
{
    Driver drv;
    expect_accepted(
        drv.matcher().script_order(
            d::OrderId{1}, script_of({sig(1, T::ACK)}, std::vector{sig(1, T::CANCEL_CONFIRMED)})),
        "cancel: script 1");
    expect_accepted(drv.matcher().script_order(d::OrderId{2}, script_of({sig(1, T::ACK)})),
                    "cancel: script 2 (no cancel response)");
    expect_accepted(drv.matcher().script_order(
                        d::OrderId{3}, script_of({}, std::vector{sig(1, T::CANCEL_CONFIRMED)})),
                    "cancel: script 3 (never submitted)");
    expect_error(drv.matcher().request_cancel(d::OrderId{3}), E::UNKNOWN_ORDER,
                 "cancel before submit");
    expect_error(drv.matcher().request_cancel(d::OrderId{9}), E::UNKNOWN_ORDER,
                 "cancel of an unknown order");
    expect_error(drv.matcher().request_cancel(d::OrderId{0}), E::UNKNOWN_ORDER,
                 "cancel of order ID 0");
    expect_accepted(drv.matcher().submit(make_request(1, buy_limit())), "cancel: submit 1");
    expect_accepted(drv.matcher().submit(make_request(2, buy_limit())), "cancel: submit 2");
    expect_error(drv.matcher().request_cancel(d::OrderId{2}), E::CANCEL_NOT_SCRIPTED,
                 "cancel without a scripted response");
    expect_accepted(drv.matcher().request_cancel(d::OrderId{1}), "cancel 1");
    expect_error(drv.matcher().request_cancel(d::OrderId{1}), E::DUPLICATE_CANCEL, "second cancel");
    check(drv.matcher().events_returned() == 0, "cancel: request_cancel returns no events");
    const ex::EventBatch batch = drv.matcher().advance_to(t_at(5));
    check(batch.has_value() && batch.events().size() == 3, "cancel: two acks and one confirm");
    check(!drv.matcher().failed(), "cancel errors do not latch");
}

// Latched failure: no call succeeds and no event is ever returned again.
void check_latched(ad::SimulatedMatcher& m, E cause, std::string_view what)
{
    const std::string w{what};
    check(m.failed() && m.failure() == cause, w + ": latched with the cause");
    const std::uint64_t returned = m.events_returned();
    const std::size_t pending = m.events_pending();
    const auto digest = m.digest();
    expect_batch_error(m.advance_to(t_at(horizon * 1'000)), E::ADAPTER_FAILED, w + ": advance");
    expect_batch_error(m.step(), E::ADAPTER_FAILED, w + ": step");
    expect_error(m.submit(make_request(77, buy_limit())), E::ADAPTER_FAILED, w + ": submit");
    expect_error(m.request_cancel(d::OrderId{1}), E::ADAPTER_FAILED, w + ": cancel");
    expect_error(m.script_order(d::OrderId{78}, script_of({})), E::ADAPTER_FAILED, w + ": script");
    check(m.events_returned() == returned && m.events_pending() == pending && m.digest() == digest,
          w + ": nothing changes after the latch");
    check(m.failure() == cause, w + ": the first cause is kept");
}

void test_clock_regression()
{
    const auto terms = buy_limit();
    // advance_to earlier than the latest time.
    {
        Driver drv;
        expect_accepted(drv.matcher().script_order(
                            d::OrderId{1}, script_of({sig(10, T::ACK), fill(80, T::FULL_FILL, 100)},
                                                     std::vector{sig(1, T::CANCEL_CONFIRMED)})),
                        "regression: script");
        expect_accepted(drv.matcher().submit(make_request(1, terms)), "regression: submit");
        const ex::EventBatch first = drv.matcher().advance_to(t_at(50));
        check(first.has_value() && first.events().size() == 1, "regression: ack delivered");
        expect_batch_error(drv.matcher().advance_to(t_at(49)), E::CLOCK_REGRESSION,
                           "regression: advance_to backward");
        check(drv.matcher().latest_time() == t_at(50), "regression: latest time not moved back");
        check_latched(drv.matcher(), E::CLOCK_REGRESSION, "regression: advance_to");
        check(drv.matcher().events_pending() == 1, "regression: pending fill never delivered");
    }
    // submit with the injected clock moved back.
    {
        Driver drv;
        expect_accepted(drv.matcher().script_order(d::OrderId{1}, script_of({sig(1, T::ACK)})),
                        "regression submit: script");
        const ex::EventBatch first = drv.matcher().advance_to(t_at(20));
        check(first.has_value(), "regression submit: step to 20");
        drv.clock().set_time(t_at(19));
        expect_error(drv.matcher().submit(make_request(1, terms)), E::CLOCK_REGRESSION,
                     "regression: submit with an earlier clock");
        check_latched(drv.matcher(), E::CLOCK_REGRESSION, "regression: submit");
    }
    // request_cancel with the injected clock moved back.
    {
        Driver drv;
        expect_accepted(drv.matcher().script_order(
                            d::OrderId{1},
                            script_of({sig(1, T::ACK)}, std::vector{sig(1, T::CANCEL_CONFIRMED)})),
                        "regression cancel: script");
        drv.clock().set_time(t_at(20));
        expect_accepted(drv.matcher().submit(make_request(1, terms)), "regression cancel: submit");
        drv.clock().set_time(t_at(19));
        expect_error(drv.matcher().request_cancel(d::OrderId{1}), E::CLOCK_REGRESSION,
                     "regression: cancel with an earlier clock");
        check_latched(drv.matcher(), E::CLOCK_REGRESSION, "regression: cancel");
    }
    // step with the injected clock moved back.
    {
        Driver drv;
        drv.clock().set_time(t_at(20));
        check(drv.matcher().step().has_value(), "regression step: first step");
        drv.clock().set_time(t_at(19));
        expect_batch_error(drv.matcher().step(), E::CLOCK_REGRESSION, "regression: step");
        check_latched(drv.matcher(), E::CLOCK_REGRESSION, "regression: step");
    }
}

void test_time_overflow()
{
    constexpr std::int64_t i64_max = std::numeric_limits<std::int64_t>::max();
    Driver drv;
    expect_accepted(drv.matcher().script_order(
                        d::OrderId{1}, script_of({sig(0, T::ACK), sig(10, T::EXPIRY)},
                                                 std::vector{sig(10, T::CANCEL_CONFIRMED)})),
                    "overflow: script");
    const auto terms = buy_limit();
    const auto request = make_request(1, terms, t_at(0), d::Timestamp{i64_max});
    drv.clock().set_time(d::Timestamp{i64_max - 5});
    expect_error(drv.matcher().submit(request), E::TIME_OVERFLOW, "overflow: submit");
    check(drv.matcher().events_pending() == 0, "overflow: nothing scheduled");
    check(!drv.matcher().failed(), "overflow: refusal does not latch");

    // Accepted earlier; the cancel response time overflows.
    Driver later;
    expect_accepted(
        later.matcher().script_order(
            d::OrderId{1}, script_of({sig(0, T::ACK)}, std::vector{sig(10, T::CANCEL_CONFIRMED)})),
        "overflow cancel: script");
    later.clock().set_time(d::Timestamp{i64_max - 20});
    expect_accepted(later.matcher().submit(request), "overflow cancel: submit");
    later.clock().set_time(d::Timestamp{i64_max - 5});
    expect_error(later.matcher().request_cancel(d::OrderId{1}), E::TIME_OVERFLOW,
                 "overflow: cancel");
    check(later.matcher().events_pending() == 1, "overflow cancel: only the ack is pending");
    expect_accepted(later.matcher().script_order(d::OrderId{2}, script_of({})),
                    "overflow cancel: matcher still usable");
}

void test_identity()
{
    const d::ManualClock fixed_clock{t_at(0)};
    check(!ad::SimulatedMatcher::create(fixed_clock,
                                        {d::ProducerId{0}, d::ContractId{1}, d::SequenceNumber{1}}),
          "identity: producer 0 refused");
    check(!ad::SimulatedMatcher::create(fixed_clock,
                                        {d::ProducerId{1}, d::ContractId{0}, d::SequenceNumber{1}}),
          "identity: event ID 0 refused");
    check(!ad::SimulatedMatcher::create(fixed_clock,
                                        {d::ProducerId{1}, d::ContractId{1}, d::SequenceNumber{0}}),
          "identity: sequence 0 refused");

    constexpr std::uint64_t u64_max = std::numeric_limits<std::uint64_t>::max();
    const ad::SimulatedMatcherIdentity last_sequence{d::ProducerId{1}, d::ContractId{1},
                                                     d::SequenceNumber{u64_max}};
    const ad::SimulatedMatcherIdentity last_event_id{d::ProducerId{1}, d::ContractId{u64_max},
                                                     d::SequenceNumber{1}};
    for (const auto& [name, identity] : {std::pair{std::string{"sequence"}, last_sequence},
                                         std::pair{std::string{"event ID"}, last_event_id}}) {
        // The last value can be used once.
        Driver one{identity};
        expect_accepted(one.matcher().script_order(d::OrderId{1}, script_of({sig(1, T::ACK)})),
                        "identity " + name + ": script one");
        expect_accepted(one.matcher().submit(make_request(1, buy_limit())),
                        "identity " + name + ": submit one");
        const ex::EventBatch single = one.matcher().advance_to(t_at(1));
        check(single.has_value() && single.events().size() == 1,
              "identity " + name + ": the last value is usable");

        // Two events due in one batch: the batch fails whole and latches.
        Driver two{identity};
        expect_accepted(two.matcher().script_order(
                            d::OrderId{1}, script_of({sig(1, T::ACK), fill(1, T::FULL_FILL, 100)})),
                        "identity " + name + ": script two");
        expect_accepted(two.matcher().submit(make_request(1, buy_limit())),
                        "identity " + name + ": submit two");
        const auto empty_digest = two.matcher().digest();
        expect_batch_error(two.matcher().advance_to(t_at(1)), E::IDENTITY_EXHAUSTED,
                           "identity " + name + ": exhausted mid-batch");
        check(two.matcher().events_returned() == 0 && two.matcher().events_pending() == 2 &&
                  two.matcher().digest() == empty_digest,
              "identity " + name + ": no partial batch is returned or hashed");
        check_latched(two.matcher(), E::IDENTITY_EXHAUSTED, "identity " + name);
    }
}

// ---------------------------------------------------------------------------
// Source scans
// ---------------------------------------------------------------------------

constexpr std::array<std::string_view, 40> banned_tokens{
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
    // Requests are only received here, never issued (INV-01, rule R2).
    for (const std::string_view token :
         {"ExecutionRequestIssuer", "ExecutionIssuanceKey", "::issue("}) {
        check(text.find(token) == std::string::npos,
              "no request issuance token '" + std::string{token} + "' in " + file.string());
    }
    // Includes: the standard library, trading_platform/domain and execution,
    // the SHA-256 header, and the matcher's own header only.
    std::istringstream lines{text};
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("#include <trading_platform/", 0) == 0) {
            const bool allowed =
                line.rfind("#include <trading_platform/domain/", 0) == 0 ||
                line.rfind("#include <trading_platform/execution/", 0) == 0 ||
                line.rfind("#include <trading_platform/audit/sha256.hpp>", 0) == 0 ||
                line.rfind("#include <trading_platform/adapters/simulated_matcher.hpp>", 0) == 0;
            check(allowed, "allowed include in " + file.string() + ": " + line);
        } else if (line.rfind("#include \"", 0) == 0) {
            check(false, "no quoted include in " + file.string() + ": " + line);
        }
    }
}

void test_source_scan(const std::filesystem::path& root)
{
    const auto inc = root / "include" / "trading_platform";
    std::vector<std::filesystem::path> files{inc / "adapters" / "simulated_matcher.hpp"};
    for (const auto& dir : {inc / "execution", root / "src" / "adapter_sim_matcher"}) {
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
    check(files.size() == 3, "port header, matcher header, and matcher source scanned");
    for (const auto& file : files) {
        scan_file(file);
    }

    // The execution port depends on domain contracts only.
    const std::string port = read_text(inc / "execution" / "execution_port.hpp");
    check(port.find("trading_platform/audit") == std::string::npos &&
              port.find("trading_platform/adapters") == std::string::npos,
          "execution port includes no audit or adapter header");

    // Positive controls: the scan finds file I/O and the wall clock.
    check(!banned_tokens_in(read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp"))
               .empty(),
          "scan detects file I/O in the file adapter (positive control)");
    check(!banned_tokens_in(read_text(inc / "adapters" / "system_clock.hpp")).empty(),
          "scan detects the wall-clock adapter (positive control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: sim_matcher_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_scenarios();
    test_expired_request();
    test_state_coverage();
    test_determinism();
    test_tie_breaking();
    test_explicit_stepping();
    test_encoding();
    test_fill_bounds();
    test_script_validation();
    test_cancel_rules();
    test_clock_regression();
    test_time_overflow();
    test_identity();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("sim_matcher_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
