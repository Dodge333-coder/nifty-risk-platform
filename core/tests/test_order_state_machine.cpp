// Unit tests for the order state machine (TPLAT-012).
// Self-contained and offline; no external test framework.
//
// Usage: order_state_machine_test <repository docs directory>
// The docs directory is used to compare the states, the Terminal column, and
// the From/To columns of the transition table in order-state-machine.md with
// the implementation. Checks are runtime code and are unaffected by NDEBUG
// (ADR-0002 decision 7).

#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/order_state_machine.hpp>
#include <trading_platform/domain/primitives.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace d = trading_platform::domain;

namespace {

using E = d::OrderTransitionEvent;
using S = d::OrderState;
using Outcome = d::TransitionOutcome;
using Reason = d::InvalidTransitionReason;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

static_assert(!std::is_default_constructible_v<d::OrderStateMachine>);
static_assert(std::is_copy_constructible_v<d::OrderStateMachine>);
static_assert(std::is_nothrow_move_constructible_v<d::OrderStateMachine>);
static_assert(std::is_aggregate_v<d::OrderInput>);
static_assert(std::is_aggregate_v<d::OrderTransition>);
static_assert(
    !std::is_constructible_v<d::OrderStateMachine, d::OrderId, d::OrderTerms, d::Timestamp>,
    "construction only through the validating factory");
static_assert(!std::is_reference_v<decltype(std::declval<d::OrderStateMachine&>().state())>);
static_assert(std::is_const_v<
              std::remove_reference_t<decltype(std::declval<d::OrderStateMachine&>().terms())>>);

static_assert(d::all_order_transition_events.size() == 25);
static_assert(static_cast<int>(E::SEND_BLOCKED) == 24);
static_assert(d::to_string(E::SEND_BLOCKED) == "SEND_BLOCKED");
static_assert(d::to_string(E::CANCEL_REJECTED_FILLED) == "CANCEL_REJECTED_FILLED");
static_assert(d::to_string(Outcome::LATE_FILL_ANOMALY) == "LATE_FILL_ANOMALY");
static_assert(d::to_string(Reason::CONTRADICTS_CANCEL_REJECT) == "CONTRADICTS_CANCEL_REJECT");
static_assert(d::is_resolution_target(S::FILLED));
static_assert(!d::is_resolution_target(S::SUBMISSION_PENDING));
static_assert(d::OrderInput::signal(E::ACK, d::Timestamp{1}) ==
              d::OrderInput{E::ACK, d::Timestamp{1}, std::nullopt, std::nullopt, std::nullopt});

// Event numeric values are journaled: they equal their index and never move.
constexpr bool events_numbered_in_order()
{
    for (std::size_t i = 0; i < d::all_order_transition_events.size(); ++i) {
        if (static_cast<std::size_t>(d::all_order_transition_events[i]) != i) {
            return false;
        }
    }
    return true;
}
static_assert(events_numbered_in_order());

// ---------------------------------------------------------------------------
// Runtime harness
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

std::string name(S s) { return std::string{d::to_string(s)}; }
std::string name(E e) { return std::string{d::to_string(e)}; }

constexpr std::int64_t ordered_qty = 50;
constexpr std::int64_t pf_path_fill = 10;  // Fill used to reach PARTIALLY_FILLED.

std::int64_t g_time = 1'000'000;

d::Timestamp tick()
{
    g_time += 1'000;
    return d::Timestamp{g_time};
}

d::OrderTerms terms(std::int64_t quantity)
{
    const auto t = d::OrderTerms::create(d::InstrumentId{101}, d::StrategyId{5}, d::Side::BUY,
                                         d::Quantity{quantity}, d::OrderType::LIMIT,
                                         d::Price::parse("245.5").value(), d::TimeInForce::DAY);
    check(t.has_value(), "test terms are valid");
    return t.value();
}

d::OrderStateMachine new_order(std::int64_t quantity = ordered_qty)
{
    const auto m = d::OrderStateMachine::create(d::OrderId{7001}, terms(quantity), tick());
    check(m.has_value(), "test order is valid");
    return m.value();
}

d::OrderInput sig(E e) { return d::OrderInput::signal(e, tick()); }
d::OrderInput fill(E e, std::int64_t q) { return d::OrderInput::fill(e, d::Quantity{q}, tick()); }
d::OrderInput report(E e, std::int64_t q)
{
    return d::OrderInput::query_result(e, d::Quantity{q}, tick());
}
d::OrderInput resolve(S s, std::int64_t q)
{
    return d::OrderInput::resolution(s, d::Quantity{q}, tick());
}

// Applies a step that must be a valid transition.
void step(d::OrderStateMachine& m, const d::OrderInput& in, std::string_view what)
{
    const auto t = m.apply(in);
    const bool ok = t.outcome == Outcome::APPLIED;
    check(ok, std::string{"path step applied: "} + std::string{what});
    if (!ok) {
        std::fprintf(stderr, "      %s --%s--> %s\n", name(t.from).c_str(), name(in.event).c_str(),
                     name(t.to).c_str());
    }
}

// Reaches `target` through valid transitions only. Cumulative filled is zero
// except in PARTIALLY_FILLED (pf_path_fill) and FILLED (ordered).
d::OrderStateMachine drive_to(S target, std::int64_t quantity = ordered_qty)
{
    auto m = new_order(quantity);
    const auto to_submission_pending = [&] {
        step(m, sig(E::RMS_APPROVE), "approve");
        step(m, sig(E::SEND_ACCEPTED), "send accepted");
    };
    const auto to_acknowledged = [&] {
        to_submission_pending();
        step(m, sig(E::ACK), "ack");
    };
    const auto to_cancel_pending = [&] {
        to_acknowledged();
        step(m, sig(E::CANCEL_APPROVED), "cancel approved");
        step(m, sig(E::CANCEL_SENT), "cancel sent");
    };
    switch (target) {
    case S::INTENT_RECEIVED:
        break;
    case S::RMS_REJECTED:
        step(m, sig(E::RMS_REJECT), "rms reject");
        break;
    case S::RISK_APPROVED:
        step(m, sig(E::RMS_APPROVE), "approve");
        break;
    case S::SUBMISSION_PENDING:
        to_submission_pending();
        break;
    case S::SUBMITTED_UNKNOWN:
        to_submission_pending();
        step(m, sig(E::SEND_OUTCOME_UNKNOWN), "send outcome unknown");
        break;
    case S::ACKNOWLEDGED:
        to_acknowledged();
        break;
    case S::PARTIALLY_FILLED:
        to_acknowledged();
        step(m, fill(E::PARTIAL_FILL, pf_path_fill), "partial fill");
        break;
    case S::FILLED:
        to_acknowledged();
        step(m, fill(E::FULL_FILL, quantity), "full fill");
        break;
    case S::REJECTED:
        to_submission_pending();
        step(m, sig(E::VENUE_REJECT), "venue reject");
        break;
    case S::CANCEL_REQUESTED:
        to_acknowledged();
        step(m, sig(E::CANCEL_APPROVED), "cancel approved");
        break;
    case S::CANCEL_PENDING:
        to_cancel_pending();
        break;
    case S::CANCELLED:
        to_cancel_pending();
        step(m, sig(E::CANCEL_CONFIRMED), "cancel confirmed");
        break;
    case S::EXPIRED:
        to_acknowledged();
        step(m, sig(E::EXPIRY), "expiry");
        break;
    case S::RECONCILIATION_REQUIRED:
        to_submission_pending();
        step(m, sig(E::SEND_OUTCOME_UNKNOWN), "send outcome unknown");
        step(m, sig(E::QUERY_UNAVAILABLE), "query unavailable");
        break;
    }
    check(m.state() == target, "drive_to reaches " + name(target));
    return m;
}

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

// Checks an invalid outcome and that nothing but state, time, and last event
// changed.
void check_invalid(const d::OrderStateMachine& before, d::OrderStateMachine& m,
                   const d::OrderInput& in, Reason reason, const std::string& what)
{
    const auto t = m.apply(in);
    const bool ok = t.outcome == Outcome::INVALID && t.invalid_reason == reason &&
                    t.to == S::RECONCILIATION_REQUIRED && t.from == before.state() &&
                    m.state() == S::RECONCILIATION_REQUIRED;
    check(ok, what + ": invalid (" + std::string{d::to_string(reason)} +
                  ") to RECONCILIATION_REQUIRED");
    if (!ok) {
        std::fprintf(stderr, "      outcome %s reason %s to %s\n",
                     std::string{d::to_string(t.outcome)}.c_str(),
                     t.invalid_reason ? std::string{d::to_string(*t.invalid_reason)}.c_str()
                                      : "none",
                     name(t.to).c_str());
    }
    check(m.cumulative_filled() == before.cumulative_filled() &&
              t.cumulative_filled == before.cumulative_filled() &&
              m.remaining_quantity() == before.remaining_quantity(),
          what + ": no quantity applied");
    check(m.client_order_id() == before.client_order_id() && m.terms() == before.terms(),
          what + ": identity and terms unchanged");
    check(m.last_event() == in.event && m.last_transition_at() == in.at && t.input == in,
          what + ": invalid attempt recorded as last event");
    check(!m.cancel_rejected_as_filled(), what + ": cancel-rejected flag cleared");
}

// ---------------------------------------------------------------------------
// Creation and initial state
// ---------------------------------------------------------------------------

void test_creation()
{
    const auto bad = d::OrderStateMachine::create(d::OrderId{0}, terms(ordered_qty), tick());
    check(!bad.has_value() && bad.error() == d::ContractError::INVALID_ORDER_ID,
          "zero client order ID rejected");

    const d::Timestamp created{5'000};
    const auto m = d::OrderStateMachine::create(d::OrderId{42}, terms(ordered_qty), created);
    check(m.has_value(), "valid order created");
    const auto& o = m.value();
    check(o.state() == S::INTENT_RECEIVED, "initial state INTENT_RECEIVED");
    check(o.client_order_id() == d::OrderId{42}, "client order ID kept");
    check(o.terms() == terms(ordered_qty), "terms kept");
    check(o.ordered_quantity() == d::Quantity{ordered_qty}, "ordered quantity from terms");
    check(o.cumulative_filled() == d::Quantity{0}, "nothing filled initially");
    check(o.remaining_quantity() == d::Quantity{ordered_qty}, "remaining equals ordered");
    check(o.last_transition_at() == created, "last transition time is creation time");
    check(!o.last_event().has_value(), "no last event before the first input");
    check(!o.cancel_rejected_as_filled(), "cancel-rejected flag clear initially");
}

// ---------------------------------------------------------------------------
// Transition table rows, compared with the document
// ---------------------------------------------------------------------------

using StepFn = std::function<d::OrderInput(const d::OrderStateMachine&)>;

struct RowCase {
    std::vector<StepFn> steps;
    S expected;
};

struct RowSpec {
    std::vector<S> from;  // Empty with any_non_terminal.
    bool any_non_terminal;
    bool that_state;  // To column is "That state".
    std::vector<RowCase> cases;
};

StepFn s_(E e)
{
    return [e](const d::OrderStateMachine&) { return sig(e); };
}
StepFn partial_(std::int64_t q)
{
    return [q](const d::OrderStateMachine&) { return fill(E::PARTIAL_FILL, q); };
}
// Final fill of whatever remains.
StepFn final_()
{
    return [](const d::OrderStateMachine& m) {
        return fill(E::FULL_FILL, m.remaining_quantity().value());
    };
}
StepFn report_(E e, std::int64_t q)
{
    return [e, q](const d::OrderStateMachine&) { return report(e, q); };
}
StepFn resolve_(S s, std::int64_t q)
{
    return [s, q](const d::OrderStateMachine&) { return resolve(s, q); };
}

// One entry per row of order-state-machine.md section 2, in document order.
std::vector<RowSpec> documented_rows()
{
    const auto one = [](std::vector<S> from, std::vector<RowCase> cases) {
        return RowSpec{std::move(from), false, false, std::move(cases)};
    };
    return {
        one({S::INTENT_RECEIVED}, {{{s_(E::RMS_REJECT)}, S::RMS_REJECTED}}),
        one({S::INTENT_RECEIVED}, {{{s_(E::RMS_APPROVE)}, S::RISK_APPROVED}}),
        one({S::RISK_APPROVED}, {{{s_(E::SEND_ACCEPTED)}, S::SUBMISSION_PENDING}}),
        one({S::RISK_APPROVED}, {{{s_(E::APPROVAL_EXPIRED)}, S::RMS_REJECTED}}),
        one({S::RISK_APPROVED}, {{{s_(E::SEND_BLOCKED)}, S::RMS_REJECTED}}),
        one({S::SUBMISSION_PENDING}, {{{s_(E::ACK)}, S::ACKNOWLEDGED}}),
        one({S::SUBMISSION_PENDING}, {{{s_(E::VENUE_REJECT)}, S::REJECTED}}),
        one({S::SUBMISSION_PENDING}, {{{s_(E::SEND_OUTCOME_UNKNOWN)}, S::SUBMITTED_UNKNOWN}}),
        one({S::SUBMISSION_PENDING},
            {{{partial_(3)}, S::PARTIALLY_FILLED}, {{final_()}, S::FILLED}}),
        one({S::SUBMITTED_UNKNOWN}, {{{report_(E::QUERY_FOUND_WORKING, 0)}, S::ACKNOWLEDGED}}),
        one({S::SUBMITTED_UNKNOWN},
            {{{report_(E::QUERY_FOUND_PARTIALLY_FILLED, 20)}, S::PARTIALLY_FILLED},
             {{report_(E::QUERY_FOUND_FILLED, ordered_qty)}, S::FILLED}}),
        one({S::SUBMITTED_UNKNOWN}, {{{report_(E::QUERY_FOUND_REJECTED, 0)}, S::REJECTED}}),
        one({S::SUBMITTED_UNKNOWN}, {{{s_(E::QUERY_NOT_FOUND)}, S::RECONCILIATION_REQUIRED}}),
        one({S::SUBMITTED_UNKNOWN}, {{{s_(E::QUERY_UNAVAILABLE)}, S::RECONCILIATION_REQUIRED}}),
        one({S::ACKNOWLEDGED}, {{{partial_(3)}, S::PARTIALLY_FILLED}}),
        one({S::ACKNOWLEDGED}, {{{final_()}, S::FILLED}}),
        one({S::ACKNOWLEDGED},
            {{{s_(E::CANCEL_CONFIRMED)}, S::CANCELLED}, {{s_(E::EXPIRY)}, S::EXPIRED}}),
        one({S::ACKNOWLEDGED, S::PARTIALLY_FILLED},
            {{{s_(E::CANCEL_APPROVED)}, S::CANCEL_REQUESTED}}),
        one({S::PARTIALLY_FILLED}, {{{partial_(3)}, S::PARTIALLY_FILLED}}),
        one({S::PARTIALLY_FILLED}, {{{final_()}, S::FILLED}}),
        one({S::PARTIALLY_FILLED}, {{{s_(E::EXPIRY)}, S::EXPIRED}}),
        one({S::CANCEL_REQUESTED}, {{{s_(E::CANCEL_SENT)}, S::CANCEL_PENDING}}),
        one({S::CANCEL_PENDING}, {{{s_(E::CANCEL_CONFIRMED)}, S::CANCELLED}}),
        one({S::CANCEL_PENDING}, {{{partial_(3)}, S::CANCEL_PENDING}}),
        one({S::CANCEL_PENDING}, {{{final_()}, S::FILLED}}),
        one({S::CANCEL_PENDING}, {{{s_(E::CANCEL_REJECTED_FILLED), final_()}, S::FILLED}}),
        one({S::CANCEL_PENDING}, {{{s_(E::CANCEL_TIMEOUT)}, S::RECONCILIATION_REQUIRED},
                                  {{s_(E::DISCONNECT)}, S::RECONCILIATION_REQUIRED}}),
        RowSpec{{},
                true,
                false,
                {{{s_(E::DISCONNECT)}, S::RECONCILIATION_REQUIRED},
                 {{s_(E::RESTART)}, S::RECONCILIATION_REQUIRED}}},
        RowSpec{{S::RECONCILIATION_REQUIRED},
                false,
                true,
                {{{resolve_(S::ACKNOWLEDGED, 0)}, S::ACKNOWLEDGED},
                 {{resolve_(S::PARTIALLY_FILLED, 20)}, S::PARTIALLY_FILLED},
                 {{resolve_(S::FILLED, ordered_qty)}, S::FILLED},
                 {{resolve_(S::REJECTED, 0)}, S::REJECTED},
                 {{resolve_(S::CANCELLED, 0)}, S::CANCELLED},
                 {{resolve_(S::EXPIRED, 20)}, S::EXPIRED}}},
    };
}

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

// Body rows of the table under "## 2. Transition table".
std::vector<DocRow> read_transition_rows(const std::string& path)
{
    std::vector<DocRow> rows;
    std::ifstream in(path);
    if (!in) {
        check(false, "open " + path);
        return rows;
    }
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

// Order-state names appearing in a table cell.
std::set<std::string> state_tokens(const std::string& cell)
{
    std::set<std::string> out;
    std::string token;
    const auto flush = [&] {
        for (const S s : d::all_order_states) {
            if (token == d::to_string(s)) {
                out.insert(token);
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

void test_documented_rows(const std::string& docs)
{
    const auto doc_rows = read_transition_rows(docs + "/architecture/order-state-machine.md");
    const auto specs = documented_rows();
    check(doc_rows.size() == 29, "transition table documents 29 rows");
    check(doc_rows.size() == specs.size(), "one test row spec per documented row");

    const std::size_t n = std::min(doc_rows.size(), specs.size());
    for (std::size_t i = 0; i < n; ++i) {
        const auto& doc = doc_rows[i];
        const auto& spec = specs[i];
        const std::string label =
            "row " + std::to_string(i + 1) + " (" + doc.from + " | " + doc.event + ")";

        // From column.
        if (spec.any_non_terminal) {
            check(doc.from == "Any non-terminal" && state_tokens(doc.from).empty(),
                  label + ": From is 'Any non-terminal'");
        } else {
            std::set<std::string> expected;
            for (const S s : spec.from) {
                expected.insert(name(s));
            }
            check(state_tokens(doc.from) == expected, label + ": From states match the document");
        }
        // To column.
        if (spec.that_state) {
            check(doc.to == "That state", label + ": To is 'That state'");
        } else {
            std::set<std::string> expected;
            for (const auto& c : spec.cases) {
                expected.insert(name(c.expected));
            }
            check(state_tokens(doc.to) == expected, label + ": To states match the document");
        }

        // Execute every case from every From state.
        const std::vector<S> from = spec.any_non_terminal ? non_terminal_states() : spec.from;
        for (const S s : from) {
            for (const auto& c : spec.cases) {
                auto m = drive_to(s);
                d::OrderTransition last{
                    m.client_order_id(),  s, s, sig(E::ACK), Outcome::INVALID, std::nullopt,
                    m.cumulative_filled()};
                bool all_applied = true;
                for (const auto& fn : c.steps) {
                    last = m.apply(fn(m));
                    all_applied = all_applied && last.outcome == Outcome::APPLIED;
                }
                const bool ok = all_applied && m.state() == c.expected && last.to == c.expected;
                check(ok, label + ": " + name(s) + " -> " + name(c.expected));
                if (!ok) {
                    std::fprintf(stderr, "      got %s outcome %s\n", name(m.state()).c_str(),
                                 std::string{d::to_string(last.outcome)}.c_str());
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Every (state, event) pair against an independent oracle
// ---------------------------------------------------------------------------

struct Expected {
    Outcome outcome;
    S to;
};

// Test-side copy of section 2 for well-formed inputs built by
// well_formed_input(). Written independently of the implementation.
Expected oracle(S s, E e)
{
    struct Edge {
        S from;
        E event;
        S to;
    };
    static const std::vector<Edge> edges = {
        {S::INTENT_RECEIVED, E::RMS_REJECT, S::RMS_REJECTED},
        {S::INTENT_RECEIVED, E::RMS_APPROVE, S::RISK_APPROVED},
        {S::RISK_APPROVED, E::SEND_ACCEPTED, S::SUBMISSION_PENDING},
        {S::RISK_APPROVED, E::APPROVAL_EXPIRED, S::RMS_REJECTED},
        {S::RISK_APPROVED, E::SEND_BLOCKED, S::RMS_REJECTED},
        {S::SUBMISSION_PENDING, E::ACK, S::ACKNOWLEDGED},
        {S::SUBMISSION_PENDING, E::VENUE_REJECT, S::REJECTED},
        {S::SUBMISSION_PENDING, E::SEND_OUTCOME_UNKNOWN, S::SUBMITTED_UNKNOWN},
        {S::SUBMISSION_PENDING, E::PARTIAL_FILL, S::PARTIALLY_FILLED},
        {S::SUBMISSION_PENDING, E::FULL_FILL, S::FILLED},
        {S::SUBMITTED_UNKNOWN, E::QUERY_FOUND_WORKING, S::ACKNOWLEDGED},
        {S::SUBMITTED_UNKNOWN, E::QUERY_FOUND_PARTIALLY_FILLED, S::PARTIALLY_FILLED},
        {S::SUBMITTED_UNKNOWN, E::QUERY_FOUND_FILLED, S::FILLED},
        {S::SUBMITTED_UNKNOWN, E::QUERY_FOUND_REJECTED, S::REJECTED},
        {S::SUBMITTED_UNKNOWN, E::QUERY_NOT_FOUND, S::RECONCILIATION_REQUIRED},
        {S::SUBMITTED_UNKNOWN, E::QUERY_UNAVAILABLE, S::RECONCILIATION_REQUIRED},
        {S::ACKNOWLEDGED, E::PARTIAL_FILL, S::PARTIALLY_FILLED},
        {S::ACKNOWLEDGED, E::FULL_FILL, S::FILLED},
        {S::ACKNOWLEDGED, E::CANCEL_CONFIRMED, S::CANCELLED},
        {S::ACKNOWLEDGED, E::EXPIRY, S::EXPIRED},
        {S::ACKNOWLEDGED, E::CANCEL_APPROVED, S::CANCEL_REQUESTED},
        {S::PARTIALLY_FILLED, E::CANCEL_APPROVED, S::CANCEL_REQUESTED},
        {S::PARTIALLY_FILLED, E::PARTIAL_FILL, S::PARTIALLY_FILLED},
        {S::PARTIALLY_FILLED, E::FULL_FILL, S::FILLED},
        {S::PARTIALLY_FILLED, E::EXPIRY, S::EXPIRED},
        {S::CANCEL_REQUESTED, E::CANCEL_SENT, S::CANCEL_PENDING},
        {S::CANCEL_PENDING, E::CANCEL_CONFIRMED, S::CANCELLED},
        {S::CANCEL_PENDING, E::PARTIAL_FILL, S::CANCEL_PENDING},
        {S::CANCEL_PENDING, E::FULL_FILL, S::FILLED},
        {S::CANCEL_PENDING, E::CANCEL_REJECTED_FILLED, S::CANCEL_PENDING},
        {S::CANCEL_PENDING, E::CANCEL_TIMEOUT, S::RECONCILIATION_REQUIRED},
        {S::RECONCILIATION_REQUIRED, E::RECONCILIATION_RESOLVED, S::ACKNOWLEDGED},
    };
    for (const auto& edge : edges) {
        if (edge.from == s && edge.event == e) {
            return {Outcome::APPLIED, edge.to};
        }
    }
    if ((e == E::DISCONNECT || e == E::RESTART) && !d::is_terminal(s)) {
        return {Outcome::APPLIED, S::RECONCILIATION_REQUIRED};
    }
    const bool late_fill_state = s == S::CANCELLED || s == S::EXPIRED || s == S::REJECTED;
    if (late_fill_state && (e == E::PARTIAL_FILL || e == E::FULL_FILL)) {
        return {Outcome::LATE_FILL_ANOMALY, S::RECONCILIATION_REQUIRED};
    }
    return {Outcome::INVALID, S::RECONCILIATION_REQUIRED};
}

// A well-formed, quantity-consistent input for `e` given the order's state.
d::OrderInput well_formed_input(E e, const d::OrderStateMachine& m)
{
    const std::int64_t filled = m.cumulative_filled().value();
    const std::int64_t remaining = m.remaining_quantity().value();
    switch (e) {
    case E::PARTIAL_FILL:
        return fill(e, 1);
    case E::FULL_FILL:
        return fill(e, remaining > 0 ? remaining : 1);
    case E::QUERY_FOUND_WORKING:
    case E::QUERY_FOUND_REJECTED:
        return report(e, 0);
    case E::QUERY_FOUND_PARTIALLY_FILLED:
        return report(e, filled + 1);
    case E::QUERY_FOUND_FILLED:
        return report(e, ordered_qty);
    case E::RECONCILIATION_RESOLVED:
        return resolve(S::ACKNOWLEDGED, filled);
    default:
        return sig(e);
    }
}

void test_state_event_matrix()
{
    int valid = 0;
    int invalid = 0;
    int late = 0;
    for (const S s : d::all_order_states) {
        for (const E e : d::all_order_transition_events) {
            auto m = drive_to(s);
            const auto before = m;
            const auto in = well_formed_input(e, m);
            const Expected want = oracle(s, e);
            const std::string label = name(s) + " x " + name(e);
            if (want.outcome == Outcome::INVALID) {
                ++invalid;
                check_invalid(before, m, in, Reason::NOT_IN_TABLE, label);
                continue;
            }
            const auto t = m.apply(in);
            const bool ok = t.outcome == want.outcome && t.to == want.to && m.state() == want.to &&
                            !t.invalid_reason.has_value() && t.from == s;
            check(ok,
                  label + ": " + std::string{d::to_string(want.outcome)} + " to " + name(want.to));
            if (!ok) {
                std::fprintf(stderr, "      got %s to %s\n",
                             std::string{d::to_string(t.outcome)}.c_str(), name(t.to).c_str());
            }
            (want.outcome == Outcome::APPLIED ? valid : late) += 1;
        }
    }
    check(valid + invalid + late == 14 * 25, "matrix covers every state and event");
    // 32 listed edges + 9 non-terminal states x 2 (disconnect, restart).
    check(valid == 32 + 9 * 2, "matrix valid pair count");
    check(late == 3 * 2, "matrix late-fill pair count");
}

// ---------------------------------------------------------------------------
// Malformed inputs are invalid in every state
// ---------------------------------------------------------------------------

void test_malformed_inputs()
{
    const auto t0 = d::Timestamp{1};
    const std::vector<std::pair<std::string, d::OrderInput>> malformed = {
        {"signal with fill quantity",
         d::OrderInput{E::ACK, t0, d::Quantity{1}, std::nullopt, std::nullopt}},
        {"signal with reported quantity",
         d::OrderInput{E::DISCONNECT, t0, std::nullopt, d::Quantity{0}, std::nullopt}},
        {"signal with resolved state",
         d::OrderInput{E::RESTART, t0, std::nullopt, std::nullopt, S::FILLED}},
        {"fill without quantity",
         d::OrderInput{E::PARTIAL_FILL, t0, std::nullopt, std::nullopt, std::nullopt}},
        {"zero fill", d::OrderInput::fill(E::PARTIAL_FILL, d::Quantity{0}, t0)},
        {"negative fill", d::OrderInput::fill(E::FULL_FILL, d::Quantity{-5}, t0)},
        {"fill with reported quantity",
         d::OrderInput{E::FULL_FILL, t0, d::Quantity{5}, d::Quantity{5}, std::nullopt}},
        {"query without reported quantity",
         d::OrderInput{E::QUERY_FOUND_FILLED, t0, std::nullopt, std::nullopt, std::nullopt}},
        {"query with negative quantity",
         d::OrderInput::query_result(E::QUERY_FOUND_WORKING, d::Quantity{-1}, t0)},
        {"query with resolved state",
         d::OrderInput{E::QUERY_FOUND_WORKING, t0, std::nullopt, d::Quantity{0}, S::ACKNOWLEDGED}},
        {"resolution without state",
         d::OrderInput{E::RECONCILIATION_RESOLVED, t0, std::nullopt, d::Quantity{0}, std::nullopt}},
        {"resolution without quantity", d::OrderInput{E::RECONCILIATION_RESOLVED, t0, std::nullopt,
                                                      std::nullopt, S::ACKNOWLEDGED}},
        {"resolution with fill quantity",
         d::OrderInput{E::RECONCILIATION_RESOLVED, t0, d::Quantity{1}, d::Quantity{0},
                       S::ACKNOWLEDGED}},
        {"unknown event value", d::OrderInput::signal(static_cast<E>(200), t0)},
    };
    for (const S s : d::all_order_states) {
        for (const auto& [what, in] : malformed) {
            auto m = drive_to(s);
            const auto before = m;
            check_invalid(before, m, in, Reason::MALFORMED_INPUT, name(s) + ": " + what);
        }
    }
    // The unknown value is recorded as given (for the journal).
    check(d::to_string(static_cast<E>(200)) == "INVALID", "unknown event value names INVALID");
}

// ---------------------------------------------------------------------------
// Fill accounting
// ---------------------------------------------------------------------------

void test_fill_accounting()
{
    auto m = drive_to(S::ACKNOWLEDGED);
    const std::array<std::int64_t, 4> partials{7, 11, 2, 13};
    std::int64_t expected_filled = 0;
    for (const auto q : partials) {
        const auto t = m.apply(fill(E::PARTIAL_FILL, q));
        expected_filled += q;
        check(t.outcome == Outcome::APPLIED && m.state() == S::PARTIALLY_FILLED,
              "partial fill applied");
        check(m.cumulative_filled() == d::Quantity{expected_filled} &&
                  t.cumulative_filled == d::Quantity{expected_filled},
              "cumulative filled is the running sum");
        check(m.remaining_quantity() == d::Quantity{ordered_qty - expected_filled},
              "remaining = ordered - filled");
    }
    const std::int64_t rest = ordered_qty - expected_filled;
    check(rest > 1, "fixture leaves room for the final checks");

    // A partial fill that would complete the order is a type mismatch.
    {
        auto copy = m;
        check_invalid(m, copy, fill(E::PARTIAL_FILL, rest), Reason::FILL_TYPE_MISMATCH,
                      "partial fill completing the order");
    }
    // A full fill that does not complete the order is a type mismatch.
    {
        auto copy = m;
        check_invalid(m, copy, fill(E::FULL_FILL, rest - 1), Reason::FILL_TYPE_MISMATCH,
                      "full fill short of the order");
    }
    // Overfill, as partial and as full.
    {
        auto copy = m;
        check_invalid(m, copy, fill(E::PARTIAL_FILL, rest + 1), Reason::OVERFILL,
                      "partial overfill");
        auto copy2 = m;
        check_invalid(m, copy2, fill(E::FULL_FILL, rest + 1), Reason::OVERFILL, "full overfill");
    }

    const auto t = m.apply(fill(E::FULL_FILL, rest));
    check(t.outcome == Outcome::APPLIED && m.state() == S::FILLED, "final fill fills the order");
    check(m.cumulative_filled() == d::Quantity{ordered_qty} &&
              m.remaining_quantity() == d::Quantity{0},
          "filled order has nothing remaining");

    // FILLED is terminal: a further fill is invalid and not applied.
    {
        const auto before = m;
        check_invalid(before, m, fill(E::PARTIAL_FILL, 1), Reason::NOT_IN_TABLE,
                      "fill after FILLED");
    }

    // Fill before ack.
    {
        auto p = drive_to(S::SUBMISSION_PENDING);
        const auto t1 = p.apply(fill(E::PARTIAL_FILL, 4));
        check(t1.outcome == Outcome::APPLIED && p.state() == S::PARTIALLY_FILLED &&
                  p.cumulative_filled() == d::Quantity{4},
              "fill before ack accepted (partial)");
        auto f = drive_to(S::SUBMISSION_PENDING);
        const auto t2 = f.apply(fill(E::FULL_FILL, ordered_qty));
        check(t2.outcome == Outcome::APPLIED && f.state() == S::FILLED &&
                  f.remaining_quantity() == d::Quantity{0},
              "fill before ack accepted (full)");
    }

    // Checked arithmetic at the int64 edge: an order for INT64_MAX.
    {
        constexpr std::int64_t big = std::numeric_limits<std::int64_t>::max();
        auto b = drive_to(S::ACKNOWLEDGED, big);
        check(b.apply(fill(E::PARTIAL_FILL, big - 1)).outcome == Outcome::APPLIED,
              "INT64_MAX order: partial fill of all but one");
        auto overflow = b;
        check_invalid(b, overflow, fill(E::FULL_FILL, big), Reason::OVERFILL,
                      "fill whose sum overflows int64");
        const auto last = b.apply(fill(E::FULL_FILL, 1));
        check(last.outcome == Outcome::APPLIED && b.state() == S::FILLED &&
                  b.cumulative_filled() == d::Quantity{big},
              "INT64_MAX order fills exactly");
    }
}

// ---------------------------------------------------------------------------
// Cancel/fill races
// ---------------------------------------------------------------------------

void test_cancel_fill_races()
{
    // Partial fills during CANCEL_PENDING update the cumulative quantity.
    {
        auto m = drive_to(S::PARTIALLY_FILLED);
        step(m, sig(E::CANCEL_APPROVED), "cancel approved from PARTIALLY_FILLED");
        step(m, sig(E::CANCEL_SENT), "cancel sent");
        check(m.state() == S::CANCEL_PENDING && m.cumulative_filled() == d::Quantity{pf_path_fill},
              "fills carried into CANCEL_PENDING");
        const auto t1 = m.apply(fill(E::PARTIAL_FILL, 5));
        const auto t2 = m.apply(fill(E::PARTIAL_FILL, 6));
        check(t1.outcome == Outcome::APPLIED && t2.outcome == Outcome::APPLIED &&
                  m.state() == S::CANCEL_PENDING,
              "race partial fills stay in CANCEL_PENDING");
        check(!m.cancel_rejected_as_filled(),
              "race partial fills do not set the cancel-reject flag");
        check(m.cumulative_filled() == d::Quantity{pf_path_fill + 5 + 6} &&
                  m.remaining_quantity() == d::Quantity{ordered_qty - pf_path_fill - 5 - 6},
              "race partial fills are counted");
        const auto t3 = m.apply(sig(E::CANCEL_CONFIRMED));
        check(t3.outcome == Outcome::APPLIED && m.state() == S::CANCELLED &&
                  m.cumulative_filled() == d::Quantity{pf_path_fill + 5 + 6},
              "cancel confirmed after race fills keeps the filled quantity");
    }
    // Final fill wins the race.
    {
        auto m = drive_to(S::CANCEL_PENDING);
        step(m, fill(E::PARTIAL_FILL, 20), "race partial");
        const auto t = m.apply(fill(E::FULL_FILL, ordered_qty - 20));
        check(t.outcome == Outcome::APPLIED && m.state() == S::FILLED &&
                  m.cumulative_filled() == d::Quantity{ordered_qty},
              "final fill during CANCEL_PENDING fills the order");
    }
    // Cancel rejected as already filled: FILLED once the fill is confirmed.
    {
        auto m = drive_to(S::CANCEL_PENDING);
        const auto t1 = m.apply(sig(E::CANCEL_REJECTED_FILLED));
        check(t1.outcome == Outcome::APPLIED && m.state() == S::CANCEL_PENDING &&
                  m.cancel_rejected_as_filled(),
              "cancel rejected as filled waits in CANCEL_PENDING for the fill");
        check(m.remaining_quantity() == d::Quantity{ordered_qty},
              "remainder still counted until the fill arrives");
        step(m, fill(E::PARTIAL_FILL, 30), "partial fill after cancel reject");
        check(m.state() == S::CANCEL_PENDING && m.cancel_rejected_as_filled(),
              "flag kept across a partial fill");
        const auto t2 = m.apply(fill(E::FULL_FILL, ordered_qty - 30));
        check(t2.outcome == Outcome::APPLIED && m.state() == S::FILLED &&
                  !m.cancel_rejected_as_filled(),
              "fill confirmation after cancel reject moves to FILLED");
    }
    // A cancel confirmation contradicting "already filled" is invalid.
    {
        auto m = drive_to(S::CANCEL_PENDING);
        step(m, sig(E::CANCEL_REJECTED_FILLED), "cancel rejected as filled");
        const auto before = m;
        check_invalid(before, m, sig(E::CANCEL_CONFIRMED), Reason::CONTRADICTS_CANCEL_REJECT,
                      "cancel confirmed after cancel rejected as filled");
    }
    // Cancel rejected as filled, then the fill never comes: timeout reconciles.
    {
        auto m = drive_to(S::CANCEL_PENDING);
        step(m, sig(E::CANCEL_REJECTED_FILLED), "cancel rejected as filled");
        const auto t = m.apply(sig(E::CANCEL_TIMEOUT));
        check(t.outcome == Outcome::APPLIED && m.state() == S::RECONCILIATION_REQUIRED &&
                  !m.cancel_rejected_as_filled(),
              "cancel timeout after cancel reject reconciles");
    }
    // Cancel rejected, then the authoritative query finds the order still
    // working (TPLAT-080; finding F3): back to working, with exactly the
    // quantity already applied.
    {
        auto m = drive_to(S::CANCEL_PENDING);
        step(m, sig(E::CANCEL_REJECTED_FILLED), "cancel rejected as filled");
        const auto t = m.apply(report(E::QUERY_FOUND_WORKING, 0));
        check(t.outcome == Outcome::APPLIED && t.from == S::CANCEL_PENDING &&
                  m.state() == S::ACKNOWLEDGED && m.cumulative_filled() == d::Quantity{0} &&
                  !m.cancel_rejected_as_filled(),
              "rejected cancel found working: ACKNOWLEDGED");
    }
    {
        auto m = drive_to(S::CANCEL_PENDING);
        step(m, fill(E::PARTIAL_FILL, 30), "race partial");
        step(m, sig(E::CANCEL_REJECTED_FILLED), "cancel rejected as filled");
        const auto t = m.apply(report(E::QUERY_FOUND_PARTIALLY_FILLED, 30));
        check(t.outcome == Outcome::APPLIED && m.state() == S::PARTIALLY_FILLED &&
                  m.cumulative_filled() == d::Quantity{30} && !m.cancel_rejected_as_filled(),
              "rejected cancel found partially filled: PARTIALLY_FILLED");
    }
    // Any other quantity, or an answer with no working row, is invalid.
    struct BadAnswer {
        std::int64_t applied;
        E event;
        std::int64_t reported;
        Reason reason;
        std::string what;
    };
    for (const BadAnswer& b : std::vector<BadAnswer>{
             {30, E::QUERY_FOUND_PARTIALLY_FILLED, 31, Reason::REPORTED_QUANTITY_MISMATCH,
              "a fill not seen here"},
             {30, E::QUERY_FOUND_PARTIALLY_FILLED, 29, Reason::FILLED_QUANTITY_DECREASED,
              "less than applied"},
             {30, E::QUERY_FOUND_WORKING, 0, Reason::FILLED_QUANTITY_DECREASED,
              "working with fills applied"},
             {0, E::QUERY_FOUND_PARTIALLY_FILLED, 0, Reason::REPORTED_QUANTITY_MISMATCH,
              "partially filled with nothing filled"},
             {0, E::QUERY_FOUND_WORKING, 1, Reason::REPORTED_QUANTITY_MISMATCH,
              "working with a fill not seen here"},
             {0, E::QUERY_FOUND_FILLED, ordered_qty, Reason::NOT_IN_TABLE,
              "found filled (no row: the fill settles it)"},
             {0, E::QUERY_FOUND_REJECTED, 0, Reason::NOT_IN_TABLE, "found rejected"},
         }) {
        auto m = drive_to(S::CANCEL_PENDING);
        if (b.applied > 0) {
            step(m, fill(E::PARTIAL_FILL, b.applied), "race partial");
        }
        step(m, sig(E::CANCEL_REJECTED_FILLED), "cancel rejected as filled");
        const auto before = m;
        check_invalid(before, m, report(b.event, b.reported), b.reason,
                      "rejected cancel answer: " + b.what);
    }
    // Without the rejection, a working answer in CANCEL_PENDING has no row.
    {
        auto m = drive_to(S::CANCEL_PENDING);
        const auto before = m;
        check_invalid(before, m, report(E::QUERY_FOUND_WORKING, 0), Reason::NOT_IN_TABLE,
                      "working answer without a rejected cancel");
    }
    // Late fill after cancel confirmed: anomaly, applied, then reconcile.
    for (const S terminal : {S::CANCELLED, S::EXPIRED, S::REJECTED}) {
        auto m = drive_to(terminal);
        const auto t = m.apply(fill(E::PARTIAL_FILL, 8));
        check(t.outcome == Outcome::LATE_FILL_ANOMALY && !t.invalid_reason.has_value() &&
                  m.state() == S::RECONCILIATION_REQUIRED &&
                  m.cumulative_filled() == d::Quantity{8},
              "late fill on " + name(terminal) + " is applied and reconciles");
        auto over = drive_to(terminal);
        const auto before = over;
        check_invalid(before, over, fill(E::PARTIAL_FILL, ordered_qty + 1), Reason::OVERFILL,
                      "late overfill on " + name(terminal));
    }
    // Fill after cancel approved but before it is sent: not in the table.
    {
        auto m = drive_to(S::CANCEL_REQUESTED);
        const auto before = m;
        check_invalid(before, m, fill(E::PARTIAL_FILL, 1), Reason::NOT_IN_TABLE,
                      "fill in CANCEL_REQUESTED (not listed)");
    }
    // Cancel timeout / disconnect from CANCEL_PENDING keeps fills.
    {
        auto m = drive_to(S::CANCEL_PENDING);
        step(m, fill(E::PARTIAL_FILL, 9), "race partial");
        const auto t = m.apply(sig(E::DISCONNECT));
        check(t.outcome == Outcome::APPLIED && m.state() == S::RECONCILIATION_REQUIRED &&
                  m.cumulative_filled() == d::Quantity{9},
              "disconnect in CANCEL_PENDING reconciles and keeps fills");
    }
}

// ---------------------------------------------------------------------------
// Query results and reconciliation
// ---------------------------------------------------------------------------

void test_query_results()
{
    struct Bad {
        E event;
        std::int64_t reported;
        Reason reason;
        std::string what;
    };
    const std::vector<Bad> bad = {
        {E::QUERY_FOUND_WORKING, 3, Reason::REPORTED_QUANTITY_MISMATCH, "working with fills"},
        {E::QUERY_FOUND_PARTIALLY_FILLED, 0, Reason::REPORTED_QUANTITY_MISMATCH,
         "partial with no fill"},
        {E::QUERY_FOUND_PARTIALLY_FILLED, ordered_qty, Reason::REPORTED_QUANTITY_MISMATCH,
         "partial with everything filled"},
        {E::QUERY_FOUND_FILLED, ordered_qty - 1, Reason::REPORTED_QUANTITY_MISMATCH,
         "filled short of the order"},
        {E::QUERY_FOUND_FILLED, ordered_qty + 1, Reason::OVERFILL, "filled above the order"},
        {E::QUERY_FOUND_REJECTED, 1, Reason::REPORTED_QUANTITY_MISMATCH, "rejected with a fill"},
    };
    for (const auto& b : bad) {
        auto m = drive_to(S::SUBMITTED_UNKNOWN);
        const auto before = m;
        check_invalid(before, m, report(b.event, b.reported), b.reason, "query: " + b.what);
    }
    auto m = drive_to(S::SUBMITTED_UNKNOWN);
    const auto t = m.apply(report(E::QUERY_FOUND_PARTIALLY_FILLED, 17));
    check(t.outcome == Outcome::APPLIED && m.state() == S::PARTIALLY_FILLED &&
              m.cumulative_filled() == d::Quantity{17} &&
              m.remaining_quantity() == d::Quantity{ordered_qty - 17},
          "query partial fill sets the cumulative quantity");

    // No path from SUBMITTED_UNKNOWN back towards a send.
    for (const E e : {E::SEND_ACCEPTED, E::RMS_APPROVE, E::ACK, E::PARTIAL_FILL, E::FULL_FILL}) {
        auto u = drive_to(S::SUBMITTED_UNKNOWN);
        const auto before = u;
        check_invalid(before, u, well_formed_input(e, u), Reason::NOT_IN_TABLE,
                      "SUBMITTED_UNKNOWN x " + name(e) + " (no resend, no unconfirmed event)");
    }
}

void test_reconciliation()
{
    // Resolution may not return to a state that leads to a send, or stay put.
    for (const S target : d::all_order_states) {
        if (d::is_resolution_target(target)) {
            continue;
        }
        auto m = drive_to(S::RECONCILIATION_REQUIRED);
        const auto before = m;
        check_invalid(before, m, resolve(target, 0), Reason::INVALID_RESOLUTION_TARGET,
                      "resolution to " + name(target));
    }
    int targets = 0;
    for (const S s : d::all_order_states) {
        targets += d::is_resolution_target(s) ? 1 : 0;
    }
    check(targets == 6, "six resolution targets");

    // Cumulative filled may not decrease through reconciliation.
    {
        auto m = drive_to(S::PARTIALLY_FILLED);
        step(m, sig(E::DISCONNECT), "disconnect with fills");
        check(m.cumulative_filled() == d::Quantity{pf_path_fill}, "fills kept in reconciliation");
        auto lower = m;
        check_invalid(m, lower, resolve(S::PARTIALLY_FILLED, pf_path_fill - 1),
                      Reason::FILLED_QUANTITY_DECREASED, "resolution lowering the fill");
        auto zero = m;
        check_invalid(m, zero, resolve(S::ACKNOWLEDGED, 0), Reason::FILLED_QUANTITY_DECREASED,
                      "resolution to ACKNOWLEDGED after fills");
        auto rejected = m;
        check_invalid(m, rejected, resolve(S::REJECTED, 0), Reason::FILLED_QUANTITY_DECREASED,
                      "resolution to REJECTED after fills");
        auto over = m;
        check_invalid(m, over, resolve(S::FILLED, ordered_qty + 1), Reason::OVERFILL,
                      "resolution above the order");
        auto mismatch = m;
        check_invalid(m, mismatch, resolve(S::CANCELLED, ordered_qty),
                      Reason::REPORTED_QUANTITY_MISMATCH, "cancelled with everything filled");
        const auto t = m.apply(resolve(S::CANCELLED, pf_path_fill + 4));
        check(t.outcome == Outcome::APPLIED && m.state() == S::CANCELLED &&
                  m.cumulative_filled() == d::Quantity{pf_path_fill + 4},
              "resolution to CANCELLED with a higher fill");
    }
    // Invalid input while already in reconciliation stays there.
    {
        auto m = drive_to(S::RECONCILIATION_REQUIRED);
        const auto before = m;
        check_invalid(before, m, sig(E::ACK), Reason::NOT_IN_TABLE, "ACK in reconciliation");
        const auto t = m.apply(resolve(S::ACKNOWLEDGED, 0));
        check(t.outcome == Outcome::APPLIED && m.state() == S::ACKNOWLEDGED,
              "resolution after an invalid attempt");
    }
    // Disconnect and restart do not apply to terminal states.
    for (const S s : d::all_order_states) {
        if (!d::is_terminal(s)) {
            continue;
        }
        for (const E e : {E::DISCONNECT, E::RESTART}) {
            auto m = drive_to(s);
            const auto before = m;
            check_invalid(before, m, sig(e), Reason::NOT_IN_TABLE,
                          name(s) + " x " + name(e) + " (terminal)");
        }
    }
}

// ---------------------------------------------------------------------------
// Transition record and determinism
// ---------------------------------------------------------------------------

void test_transition_record()
{
    auto m = drive_to(S::ACKNOWLEDGED);
    const d::Timestamp at{9'999'000'000};
    const auto in = d::OrderInput::fill(E::PARTIAL_FILL, d::Quantity{12}, at);
    const auto t = m.apply(in);
    check(t.client_order_id == d::OrderId{7001} && t.from == S::ACKNOWLEDGED &&
              t.to == S::PARTIALLY_FILLED && t.input == in && t.outcome == Outcome::APPLIED &&
              !t.invalid_reason.has_value() && t.cumulative_filled == d::Quantity{12},
          "transition record fields");
    check(m.last_transition_at() == at && m.last_event() == E::PARTIAL_FILL,
          "last transition time and event updated");
}

std::vector<d::OrderTransition> run_script()
{
    auto m = new_order();
    const std::vector<d::OrderInput> script = {
        d::OrderInput::signal(E::RMS_APPROVE, d::Timestamp{10}),
        d::OrderInput::signal(E::SEND_ACCEPTED, d::Timestamp{20}),
        d::OrderInput::fill(E::PARTIAL_FILL, d::Quantity{5}, d::Timestamp{30}),
        d::OrderInput::signal(E::CANCEL_APPROVED, d::Timestamp{40}),
        d::OrderInput::signal(E::CANCEL_SENT, d::Timestamp{50}),
        d::OrderInput::fill(E::PARTIAL_FILL, d::Quantity{5}, d::Timestamp{60}),
        d::OrderInput::signal(E::ACK, d::Timestamp{70}),  // Invalid here.
        d::OrderInput::resolution(S::PARTIALLY_FILLED, d::Quantity{15}, d::Timestamp{80}),
        d::OrderInput::fill(E::FULL_FILL, d::Quantity{ordered_qty - 15}, d::Timestamp{90}),
    };
    std::vector<d::OrderTransition> out;
    for (const auto& in : script) {
        out.push_back(m.apply(in));
    }
    return out;
}

void test_determinism()
{
    const auto a = run_script();
    const auto b = run_script();
    check(a == b, "same inputs produce identical transition records");
    check(a.size() == 9 && a[6].outcome == Outcome::INVALID && a[7].to == S::PARTIALLY_FILLED &&
              a[8].to == S::FILLED,
          "scripted sequence reaches FILLED through reconciliation");
}

// ---------------------------------------------------------------------------
// States and names against the document
// ---------------------------------------------------------------------------

struct StateRow {
    std::string name;
    std::string terminal;
};

std::vector<StateRow> read_states(const std::string& path)
{
    std::vector<StateRow> rows;
    std::ifstream in(path);
    if (!in) {
        check(false, "open " + path);
        return rows;
    }
    bool in_section = false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("## ", 0) == 0) {
            in_section = line == "## 1. States";
            continue;
        }
        if (!in_section || line.rfind("| `", 0) != 0) {
            continue;
        }
        std::vector<std::string> cells;
        std::size_t start = 1;
        for (std::size_t bar = line.find('|', start); bar != std::string::npos;
             bar = line.find('|', start)) {
            cells.push_back(trim(line.substr(start, bar - start)));
            start = bar + 1;
        }
        if (cells.size() == 3 && cells[0].size() >= 2) {
            rows.push_back(StateRow{cells[0].substr(1, cells[0].size() - 2), cells[2]});
        }
    }
    return rows;
}

void test_state_parity(const std::string& docs)
{
    const auto rows = read_states(docs + "/architecture/order-state-machine.md");
    check(rows.size() == d::all_order_states.size(), "document lists 14 order states");
    bool same = rows.size() == d::all_order_states.size();
    for (std::size_t i = 0; same && i < rows.size(); ++i) {
        const S s = d::all_order_states[i];
        same = rows[i].name == d::to_string(s) &&
               (rows[i].terminal == "Yes") == d::is_terminal(s) &&
               (rows[i].terminal == "Yes" || rows[i].terminal == "No");
    }
    check(same, "state names and Terminal column equal the document, in order");

    // Terminal states are resolution targets only when a venue can report them.
    check(!d::is_resolution_target(S::RMS_REJECTED), "RMS_REJECTED is not a resolution target");

    std::set<std::string> names;
    for (const E e : d::all_order_transition_events) {
        names.insert(name(e));
    }
    check(names.size() == d::all_order_transition_events.size() && !names.count("INVALID"),
          "event names are distinct and defined");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: order_state_machine_test <docs directory>\n");
        return 2;
    }
    const std::string docs = argv[1];

    test_creation();
    test_state_parity(docs);
    test_documented_rows(docs);
    test_state_event_matrix();
    test_malformed_inputs();
    test_fill_accounting();
    test_cancel_fill_races();
    test_query_results();
    test_reconciliation();
    test_transition_record();
    test_determinism();

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("order_state_machine_test: %d checks, %d failures (NDEBUG %s)\n", g_checks,
                g_failures, ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
