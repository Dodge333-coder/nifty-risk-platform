// Unit tests for the global trading state machine (TPLAT-013).
// Self-contained and offline; no external test framework.
//
// Usage: trading_state_machine_test <repository docs directory>
// The docs directory is used to compare the states (section 1), the From/To
// columns of the transition table (section 2), and the fail-closed trigger
// table (section 3) of trading-state-machine.md with the implementation.
// Checks are runtime code and are unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace d = trading_platform::domain;

namespace {

using E = d::TradingEvent;
using S = d::GlobalTradingState;
using R = d::ReachableTradingState;
using Cause = d::FailClosedCause;
using Mode = d::StartupMode;
using Outcome = d::TradingTransitionOutcome;
using Reason = d::TradingInvalidReason;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

static_assert(!std::is_default_constructible_v<d::TradingStateMachine>);
static_assert(std::is_copy_constructible_v<d::TradingStateMachine>);
static_assert(std::is_nothrow_move_constructible_v<d::TradingStateMachine>);
static_assert(std::is_aggregate_v<d::TradingInput>);
static_assert(std::is_aggregate_v<d::TradingTransition>);
// Restart never resumes: nothing constructs a machine in a given state.
static_assert(!std::is_constructible_v<d::TradingStateMachine, Mode, d::Timestamp>,
              "construction only through start()");
static_assert(!std::is_constructible_v<d::TradingStateMachine, S>);
static_assert(!std::is_constructible_v<d::TradingStateMachine, R>);
static_assert(!std::is_constructible_v<d::TradingStateMachine, Mode, d::Timestamp, S>);
static_assert(!std::is_constructible_v<d::TradingStateMachine, Mode, d::Timestamp, R>);
static_assert(!std::is_reference_v<decltype(std::declval<d::TradingStateMachine&>().state())>);

static_assert(d::all_trading_events.size() == 17);
static_assert(d::all_fail_closed_causes.size() == 10);
static_assert(d::all_reachable_trading_states.size() == 9);
static_assert(d::to_string(E::OPERATOR_SHUTDOWN) == "OPERATOR_SHUTDOWN");
static_assert(d::to_string(Cause::INVALID_ORDER_TRANSITION) == "INVALID_ORDER_TRANSITION");
static_assert(d::to_string(Reason::FUTURE_MODE_NOT_AUTHORIZED) == "FUTURE_MODE_NOT_AUTHORIZED");
static_assert(d::to_string(Outcome::INVALID) == "INVALID");
static_assert(d::to_string(Mode::REPLAY) == "REPLAY");
static_assert(d::disables(Cause::CONFIG_MISMATCH));
static_assert(!d::disables(Cause::KILL_SWITCH));

// Journaled numeric values equal their index and never move.
template <typename Enum, std::size_t N>
constexpr bool numbered_in_order(const std::array<Enum, N>& table)
{
    for (std::size_t i = 0; i < N; ++i) {
        if (static_cast<std::size_t>(table[i]) != i) {
            return false;
        }
    }
    return true;
}
static_assert(numbered_in_order(d::all_trading_events));
static_assert(numbered_in_order(d::all_fail_closed_causes));

// No reachable state is a future mode, and each has the numeric value of the
// GlobalTradingState of the same name.
constexpr bool reachable_states_exclude_future_modes()
{
    std::size_t future = 0;
    for (const S s : d::all_global_trading_states) {
        future += d::is_future_unauthorized(s) ? 1U : 0U;
    }
    for (const R r : d::all_reachable_trading_states) {
        const S s = d::to_global(r);
        if (d::is_future_unauthorized(s) ||
            static_cast<std::uint8_t>(s) != static_cast<std::uint8_t>(r)) {
            return false;
        }
    }
    return future == 2 &&
           d::all_reachable_trading_states.size() + future == d::all_global_trading_states.size();
}
static_assert(reachable_states_exclude_future_modes());

// The machine is usable in constant expressions: start-up to PAPER, and a
// request for LIMITED_LIVE fails closed, evaluated by the compiler.
constexpr d::OperatorId compile_time_operator{9};

constexpr S constexpr_path_to_paper()
{
    auto m = d::TradingStateMachine::start(Mode::MARKET_DATA, d::Timestamp{1});
    (void)m.apply(d::TradingInput::signal(E::CONFIG_LOADED, d::Timestamp{2}));
    (void)m.apply(d::TradingInput::signal(E::SELF_TESTS_PASSED, d::Timestamp{3}));
    (void)m.apply(d::TradingInput::signal(E::WARMUP_COMPLETE, d::Timestamp{4}));
    (void)m.apply(d::TradingInput::signal(E::RECONCILIATION_MATCH, d::Timestamp{5}));
    (void)m.apply(d::TradingInput::mode_request(E::HUMAN_ENABLE, compile_time_operator, S::PAPER,
                                                d::Timestamp{6}));
    return m.state();
}
static_assert(constexpr_path_to_paper() == S::PAPER);

constexpr d::TradingTransition constexpr_request_limited_live()
{
    auto m = d::TradingStateMachine::start(Mode::MARKET_DATA, d::Timestamp{1});
    (void)m.apply(d::TradingInput::signal(E::CONFIG_LOADED, d::Timestamp{2}));
    (void)m.apply(d::TradingInput::signal(E::SELF_TESTS_PASSED, d::Timestamp{3}));
    (void)m.apply(d::TradingInput::signal(E::WARMUP_COMPLETE, d::Timestamp{4}));
    (void)m.apply(d::TradingInput::signal(E::RECONCILIATION_MATCH, d::Timestamp{5}));
    return m.apply(d::TradingInput::mode_request(E::HUMAN_ENABLE, compile_time_operator,
                                                 S::LIMITED_LIVE, d::Timestamp{6}));
}
static_assert(constexpr_request_limited_live().to == S::HALTED);
static_assert(constexpr_request_limited_live().invalid_reason ==
              Reason::FUTURE_MODE_NOT_AUTHORIZED);
static_assert(d::TradingStateMachine::start(Mode::REPLAY, d::Timestamp{0}).state() == S::BOOT);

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
std::string name(Cause c) { return std::string{d::to_string(c)}; }

const d::OperatorId op{42};

std::int64_t g_time = 1'000'000;

d::Timestamp tick()
{
    g_time += 1'000;
    return d::Timestamp{g_time};
}

d::TradingInput sig(E e) { return d::TradingInput::signal(e, tick()); }
d::TradingInput oper(E e) { return d::TradingInput::operator_action(e, op, tick()); }
d::TradingInput request(E e, S mode) { return d::TradingInput::mode_request(e, op, mode, tick()); }
d::TradingInput enable(S mode) { return request(E::HUMAN_ENABLE, mode); }
d::TradingInput mode_change(S mode) { return request(E::OPERATOR_MODE_CHANGE, mode); }
d::TradingInput recover(bool cleared) { return d::TradingInput::recovery(op, cleared, tick()); }
d::TradingInput trig(Cause c) { return d::TradingInput::trigger(c, tick()); }

// Start configurations: every reachable state, with the flags that change how
// inputs are handled (startup mode, recorded MATCH, exit requested).
enum class Cfg : std::uint8_t {
    BOOT_MD,
    BOOT_REPLAY,
    SELF_TEST_MD,
    SELF_TEST_REPLAY,
    DATA_WARMUP,
    REPLAY,
    RECONCILING,
    RECONCILING_MATCHED,
    PAPER,
    SHADOW,
    HALTED,
    DISABLED,
    DISABLED_EXIT,
};

const std::array<Cfg, 13> all_cfgs{
    Cfg::BOOT_MD,       Cfg::BOOT_REPLAY, Cfg::SELF_TEST_MD, Cfg::SELF_TEST_REPLAY,
    Cfg::DATA_WARMUP,   Cfg::REPLAY,      Cfg::RECONCILING,  Cfg::RECONCILING_MATCHED,
    Cfg::PAPER,         Cfg::SHADOW,      Cfg::HALTED,       Cfg::DISABLED,
    Cfg::DISABLED_EXIT,
};

struct CfgInfo {
    S state;
    Mode mode;
    bool matched;
    bool exit;
    const char* label;
};

CfgInfo info(Cfg c)
{
    switch (c) {
    case Cfg::BOOT_MD:
        return {S::BOOT, Mode::MARKET_DATA, false, false, "BOOT (market data)"};
    case Cfg::BOOT_REPLAY:
        return {S::BOOT, Mode::REPLAY, false, false, "BOOT (replay)"};
    case Cfg::SELF_TEST_MD:
        return {S::SELF_TEST, Mode::MARKET_DATA, false, false, "SELF_TEST (market data)"};
    case Cfg::SELF_TEST_REPLAY:
        return {S::SELF_TEST, Mode::REPLAY, false, false, "SELF_TEST (replay)"};
    case Cfg::DATA_WARMUP:
        return {S::DATA_WARMUP, Mode::MARKET_DATA, false, false, "DATA_WARMUP"};
    case Cfg::REPLAY:
        return {S::REPLAY, Mode::REPLAY, false, false, "REPLAY"};
    case Cfg::RECONCILING:
        return {S::RECONCILING, Mode::MARKET_DATA, false, false, "RECONCILING"};
    case Cfg::RECONCILING_MATCHED:
        return {S::RECONCILING, Mode::MARKET_DATA, true, false, "RECONCILING (MATCH recorded)"};
    case Cfg::PAPER:
        return {S::PAPER, Mode::MARKET_DATA, false, false, "PAPER"};
    case Cfg::SHADOW:
        return {S::SHADOW, Mode::MARKET_DATA, false, false, "SHADOW"};
    case Cfg::HALTED:
        return {S::HALTED, Mode::MARKET_DATA, false, false, "HALTED"};
    case Cfg::DISABLED:
        return {S::DISABLED, Mode::MARKET_DATA, false, false, "DISABLED"};
    case Cfg::DISABLED_EXIT:
        return {S::DISABLED, Mode::MARKET_DATA, false, true, "DISABLED (exit requested)"};
    }
    return {S::DISABLED, Mode::MARKET_DATA, false, false, "?"};
}

// Applies a step that must be a valid transition.
void step(d::TradingStateMachine& m, const d::TradingInput& in, std::string_view what)
{
    const auto t = m.apply(in);
    const bool ok = t.outcome == Outcome::APPLIED;
    check(ok, std::string{"path step applied: "} + std::string{what});
    if (!ok) {
        std::fprintf(stderr, "      %s --%s--> %s\n", name(t.from).c_str(), name(in.event).c_str(),
                     name(t.to).c_str());
    }
}

// Reaches a configuration through valid transitions only.
d::TradingStateMachine drive(Cfg c)
{
    const CfgInfo want = info(c);
    auto m = d::TradingStateMachine::start(want.mode, tick());
    const auto to_self_test = [&] { step(m, sig(E::CONFIG_LOADED), "config loaded"); };
    const auto to_reconciling = [&] {
        to_self_test();
        step(m, sig(E::SELF_TESTS_PASSED), "self-tests passed");
        step(m, sig(E::WARMUP_COMPLETE), "warm-up complete");
    };
    switch (c) {
    case Cfg::BOOT_MD:
    case Cfg::BOOT_REPLAY:
        break;
    case Cfg::SELF_TEST_MD:
    case Cfg::SELF_TEST_REPLAY:
        to_self_test();
        break;
    case Cfg::DATA_WARMUP:
    case Cfg::REPLAY:
        to_self_test();
        step(m, sig(E::SELF_TESTS_PASSED), "self-tests passed");
        break;
    case Cfg::RECONCILING:
        to_reconciling();
        break;
    case Cfg::RECONCILING_MATCHED:
        to_reconciling();
        step(m, sig(E::RECONCILIATION_MATCH), "reconciliation match");
        break;
    case Cfg::PAPER:
        to_reconciling();
        step(m, sig(E::RECONCILIATION_MATCH), "reconciliation match");
        step(m, enable(S::PAPER), "human enable PAPER");
        break;
    case Cfg::SHADOW:
        to_reconciling();
        step(m, sig(E::RECONCILIATION_MATCH), "reconciliation match");
        step(m, enable(S::SHADOW), "human enable SHADOW");
        break;
    case Cfg::HALTED:
        to_reconciling();
        step(m, sig(E::RECONCILIATION_MISMATCH), "reconciliation mismatch");
        break;
    case Cfg::DISABLED:
        step(m, sig(E::BOOT_FAILED), "boot failed");
        break;
    case Cfg::DISABLED_EXIT:
        step(m, sig(E::BOOT_FAILED), "boot failed");
        step(m, oper(E::OPERATOR_SHUTDOWN), "operator shutdown");
        break;
    }
    const bool ok = m.state() == want.state && m.startup_mode() == want.mode &&
                    m.reconciliation_matched() == want.matched && m.exit_requested() == want.exit;
    check(ok, std::string{"drive reaches "} + want.label);
    return m;
}

// Every well-formed input: each event, with every requested mode, cause, and
// recovery flag.
std::vector<d::TradingInput> well_formed_inputs()
{
    std::vector<d::TradingInput> out;
    for (const E e : d::all_trading_events) {
        switch (e) {
        case E::HUMAN_ENABLE:
        case E::OPERATOR_MODE_CHANGE:
            for (const S s : d::all_global_trading_states) {
                out.push_back(request(e, s));
            }
            break;
        case E::OPERATOR_RECOVERY:
            out.push_back(recover(true));
            out.push_back(recover(false));
            break;
        case E::FAIL_CLOSED_TRIGGER:
            for (const Cause c : d::all_fail_closed_causes) {
                out.push_back(trig(c));
            }
            break;
        case E::OPERATOR_HARD_STOP:
        case E::OPERATOR_SHUTDOWN:
            out.push_back(oper(e));
            break;
        case E::CONFIG_LOADED:
        case E::BOOT_FAILED:
        case E::SELF_TESTS_PASSED:
        case E::SELF_TEST_FAILED:
        case E::WARMUP_COMPLETE:
        case E::RECONCILIATION_MATCH:
        case E::RECONCILIATION_MISMATCH:
        case E::RECONCILIATION_UNAVAILABLE:
        case E::UNRECOVERABLE_FAULT:
        case E::REPLAY_COMPLETE:
        case E::REPLAY_ERROR:
            out.push_back(sig(e));
            break;
        }
    }
    return out;
}

// Inputs whose optional fields do not match their event.
std::vector<std::pair<d::TradingInput, std::string>> malformed_inputs()
{
    const auto t = d::Timestamp{5};
    const d::OperatorId unset{0};
    const auto undefined_mode = static_cast<S>(11);
    const auto undefined_cause = static_cast<Cause>(10);
    const auto undefined_event = static_cast<E>(17);
    using I = d::TradingInput;
    return {
        {I{E::CONFIG_LOADED, t, op, std::nullopt, std::nullopt, false}, "signal with operator"},
        {I{E::WARMUP_COMPLETE, t, std::nullopt, S::PAPER, std::nullopt, false},
         "signal with requested mode"},
        {I{E::RECONCILIATION_MATCH, t, std::nullopt, std::nullopt, Cause::KILL_SWITCH, false},
         "signal with cause"},
        {I{E::REPLAY_COMPLETE, t, std::nullopt, std::nullopt, std::nullopt, true},
         "signal with cause cleared"},
        {I{E::OPERATOR_HARD_STOP, t, std::nullopt, std::nullopt, std::nullopt, false},
         "hard stop without operator"},
        {I{E::OPERATOR_SHUTDOWN, t, unset, std::nullopt, std::nullopt, false},
         "shutdown with unset operator"},
        {I{E::HUMAN_ENABLE, t, std::nullopt, S::PAPER, std::nullopt, false},
         "human enable without operator"},
        {I{E::HUMAN_ENABLE, t, op, std::nullopt, std::nullopt, false},
         "human enable without requested mode"},
        {I{E::HUMAN_ENABLE, t, op, undefined_mode, std::nullopt, false},
         "human enable with undefined mode"},
        {I{E::OPERATOR_MODE_CHANGE, t, unset, S::SHADOW, std::nullopt, false},
         "mode change with unset operator"},
        {I{E::OPERATOR_MODE_CHANGE, t, op, S::SHADOW, std::nullopt, true},
         "mode change with cause cleared"},
        {I{E::OPERATOR_RECOVERY, t, std::nullopt, std::nullopt, std::nullopt, true},
         "recovery without operator"},
        {I{E::OPERATOR_RECOVERY, t, op, S::RECONCILING, std::nullopt, true},
         "recovery with requested mode"},
        {I{E::FAIL_CLOSED_TRIGGER, t, std::nullopt, std::nullopt, std::nullopt, false},
         "trigger without cause"},
        {I{E::FAIL_CLOSED_TRIGGER, t, std::nullopt, std::nullopt, undefined_cause, false},
         "trigger with undefined cause"},
        {I{E::FAIL_CLOSED_TRIGGER, t, op, std::nullopt, Cause::KILL_SWITCH, false},
         "trigger with operator"},
        {I{undefined_event, t, std::nullopt, std::nullopt, std::nullopt, false}, "undefined event"},
    };
}

// ---------------------------------------------------------------------------
// Independent oracle
// ---------------------------------------------------------------------------

struct Expected {
    Outcome outcome;
    std::optional<Reason> reason;
    S to;
    bool matched_after;
    bool exit_requested;
};

S fail_closed(S s)
{
    const std::set<S> to_halted{S::RECONCILING, S::PAPER, S::SHADOW, S::HALTED};
    return to_halted.count(s) != 0 ? S::HALTED : S::DISABLED;
}

bool oracle_well_formed(const d::TradingInput& in)
{
    // {needs operator, needs mode, needs cause, may carry cause_cleared}
    struct Shape {
        bool op;
        bool mode;
        bool cause;
        bool cleared;
    };
    const std::map<E, Shape> shapes{
        {E::CONFIG_LOADED, {false, false, false, false}},
        {E::BOOT_FAILED, {false, false, false, false}},
        {E::SELF_TESTS_PASSED, {false, false, false, false}},
        {E::SELF_TEST_FAILED, {false, false, false, false}},
        {E::WARMUP_COMPLETE, {false, false, false, false}},
        {E::RECONCILIATION_MATCH, {false, false, false, false}},
        {E::RECONCILIATION_MISMATCH, {false, false, false, false}},
        {E::RECONCILIATION_UNAVAILABLE, {false, false, false, false}},
        {E::HUMAN_ENABLE, {true, true, false, false}},
        {E::OPERATOR_MODE_CHANGE, {true, true, false, false}},
        {E::FAIL_CLOSED_TRIGGER, {false, false, true, false}},
        {E::OPERATOR_RECOVERY, {true, false, false, true}},
        {E::UNRECOVERABLE_FAULT, {false, false, false, false}},
        {E::REPLAY_COMPLETE, {false, false, false, false}},
        {E::REPLAY_ERROR, {false, false, false, false}},
        {E::OPERATOR_HARD_STOP, {true, false, false, false}},
        {E::OPERATOR_SHUTDOWN, {true, false, false, false}},
    };
    const auto it = shapes.find(in.event);
    if (it == shapes.end()) {
        return false;
    }
    const Shape& sh = it->second;
    if (sh.op != in.operator_id.has_value() || (sh.op && in.operator_id->value() == 0)) {
        return false;
    }
    if (sh.mode != in.requested_mode.has_value() ||
        (sh.mode && static_cast<unsigned>(*in.requested_mode) > 10U)) {
        return false;
    }
    if (sh.cause != in.cause.has_value() || (sh.cause && static_cast<unsigned>(*in.cause) > 9U)) {
        return false;
    }
    return sh.cleared || !in.cause_cleared;
}

Expected oracle(const CfgInfo& c, const d::TradingInput& in)
{
    const auto bad = [&](Reason r) {
        return Expected{Outcome::INVALID, r, fail_closed(c.state), false, false};
    };
    const auto ok = [](S to) { return Expected{Outcome::APPLIED, std::nullopt, to, false, false}; };

    if (!oracle_well_formed(in)) {
        return bad(Reason::MALFORMED_INPUT);
    }
    if (in.requested_mode &&
        (*in.requested_mode == S::LIMITED_LIVE || *in.requested_mode == S::LIVE)) {
        return bad(Reason::FUTURE_MODE_NOT_AUTHORIZED);
    }
    if (in.event == E::OPERATOR_HARD_STOP) {
        return ok(S::DISABLED);
    }
    if (in.event == E::FAIL_CLOSED_TRIGGER &&
        (*in.cause == Cause::CONFIG_MISMATCH ||
         *in.cause == Cause::JOURNAL_WRITE_FAILURE_PERSISTENT)) {
        return ok(S::DISABLED);
    }

    // Unguarded rows of section 2.
    const std::map<std::pair<S, E>, S> plain{
        {{S::BOOT, E::CONFIG_LOADED}, S::SELF_TEST},
        {{S::BOOT, E::BOOT_FAILED}, S::DISABLED},
        {{S::SELF_TEST, E::SELF_TEST_FAILED}, S::DISABLED},
        {{S::DATA_WARMUP, E::WARMUP_COMPLETE}, S::RECONCILING},
        {{S::RECONCILING, E::RECONCILIATION_MISMATCH}, S::HALTED},
        {{S::RECONCILING, E::RECONCILIATION_UNAVAILABLE}, S::HALTED},
        {{S::PAPER, E::FAIL_CLOSED_TRIGGER}, S::HALTED},
        {{S::SHADOW, E::FAIL_CLOSED_TRIGGER}, S::HALTED},
        {{S::HALTED, E::UNRECOVERABLE_FAULT}, S::DISABLED},
        {{S::REPLAY, E::REPLAY_COMPLETE}, S::DISABLED},
        {{S::REPLAY, E::REPLAY_ERROR}, S::DISABLED},
    };
    if (const auto it = plain.find({c.state, in.event}); it != plain.end()) {
        return ok(it->second);
    }

    // Guarded rows.
    if (c.state == S::SELF_TEST && in.event == E::SELF_TESTS_PASSED) {
        if (c.mode == Mode::MARKET_DATA) {
            return ok(S::DATA_WARMUP);
        }
        if (c.mode == Mode::REPLAY) {
            return ok(S::REPLAY);
        }
        return bad(Reason::UNKNOWN_STARTUP_MODE);
    }
    if (c.state == S::RECONCILING && in.event == E::RECONCILIATION_MATCH) {
        return Expected{Outcome::APPLIED, std::nullopt, S::RECONCILING, true, false};
    }
    if (c.state == S::RECONCILING && in.event == E::HUMAN_ENABLE) {
        const S want = *in.requested_mode;
        if (want != S::PAPER && want != S::SHADOW) {
            return bad(Reason::MODE_NOT_ALLOWED);
        }
        return c.matched ? ok(want) : bad(Reason::RECONCILIATION_MATCH_MISSING);
    }
    if (c.state == S::PAPER && in.event == E::OPERATOR_MODE_CHANGE) {
        return *in.requested_mode == S::SHADOW ? ok(S::SHADOW) : bad(Reason::MODE_NOT_ALLOWED);
    }
    if (c.state == S::SHADOW && in.event == E::OPERATOR_MODE_CHANGE) {
        return bad(Reason::MODE_NOT_ALLOWED);
    }
    if (c.state == S::HALTED && in.event == E::OPERATOR_RECOVERY) {
        return in.cause_cleared ? ok(S::RECONCILING) : bad(Reason::CAUSE_NOT_CLEARED);
    }
    if (c.state == S::DISABLED && in.event == E::OPERATOR_SHUTDOWN) {
        return Expected{Outcome::APPLIED, std::nullopt, S::DISABLED, false, true};
    }
    return bad(Reason::NOT_IN_TABLE);
}

std::string describe(const d::TradingInput& in)
{
    std::string s = name(in.event);
    if (in.requested_mode) {
        s += "(" + name(*in.requested_mode) + ")";
    }
    if (in.cause) {
        s += "(" + name(*in.cause) + ")";
    }
    if (in.event == E::OPERATOR_RECOVERY) {
        s += in.cause_cleared ? "(cleared)" : "(not cleared)";
    }
    return s;
}

// Applies `in` to a machine in configuration `c` and compares every field of
// the result with the oracle. Returns the oracle's expectation.
Expected check_against_oracle(Cfg c, const d::TradingInput& in, const std::string& label)
{
    const CfgInfo ci = info(c);
    auto m = drive(c);
    const auto before = m;
    const Expected want = oracle(ci, in);
    const auto t = m.apply(in);
    const bool ok = t.outcome == want.outcome && t.invalid_reason == want.reason &&
                    t.to == want.to && t.from == ci.state && m.state() == want.to &&
                    m.reconciliation_matched() == want.matched_after &&
                    t.exit_requested == want.exit_requested &&
                    m.exit_requested() == (ci.exit || want.exit_requested) && t.input == in &&
                    m.last_event() == in.event && m.last_transition_at() == in.at &&
                    m.startup_mode() == before.startup_mode() &&
                    m.started_at() == before.started_at();
    check(ok, label);
    if (!ok) {
        std::fprintf(stderr, "      got %s %s to %s; want %s %s to %s\n",
                     std::string{d::to_string(t.outcome)}.c_str(),
                     t.invalid_reason ? std::string{d::to_string(*t.invalid_reason)}.c_str() : "-",
                     name(t.to).c_str(), std::string{d::to_string(want.outcome)}.c_str(),
                     want.reason ? std::string{d::to_string(*want.reason)}.c_str() : "-",
                     name(want.to).c_str());
    }
    check(!d::is_future_unauthorized(t.to) && !d::is_future_unauthorized(m.state()),
          label + ": no future mode entered");
    if (t.outcome == Outcome::INVALID) {
        check(t.to == S::HALTED || t.to == S::DISABLED, label + ": invalid fails closed");
    }
    return want;
}

// ---------------------------------------------------------------------------
// Start and restart
// ---------------------------------------------------------------------------

void test_start_and_restart()
{
    for (const Mode mode : {Mode::MARKET_DATA, Mode::REPLAY}) {
        const auto at = tick();
        const auto m = d::TradingStateMachine::start(mode, at);
        check(m.state() == S::BOOT && m.reachable_state() == R::BOOT,
              "start enters BOOT in mode " + std::string{d::to_string(mode)});
        check(m.startup_mode() == mode && m.started_at() == at && m.last_transition_at() == at &&
                  !m.last_event() && !m.reconciliation_matched() && !m.exit_requested(),
              "start has no history");
    }

    // Restart from every configuration: the new process starts in BOOT with
    // nothing carried over, identical to a first start.
    for (const Cfg c : all_cfgs) {
        const auto before = drive(c);
        const auto at = tick();
        const auto restarted = d::TradingStateMachine::start(before.startup_mode(), at);
        const auto fresh = d::TradingStateMachine::start(before.startup_mode(), at);
        const std::string label = std::string{"restart from "} + info(c).label;
        check(restarted.state() == S::BOOT, label + " enters BOOT");
        check(restarted == fresh, label + " carries nothing over");

        // No trading state is resumed: an operating-mode request right after
        // restart is invalid, and BOOT fails closed to DISABLED.
        auto m = restarted;
        const auto t = m.apply(enable(S::PAPER));
        check(t.outcome == Outcome::INVALID && t.invalid_reason == Reason::NOT_IN_TABLE &&
                  m.state() == S::DISABLED,
              label + ": human enable in BOOT fails closed to DISABLED");
    }
}

// ---------------------------------------------------------------------------
// Section 1 states against the document
// ---------------------------------------------------------------------------

std::string trim(std::string s)
{
    const auto first = s.find_first_not_of(' ');
    if (first == std::string::npos) {
        return {};
    }
    return s.substr(first, s.find_last_not_of(' ') - first + 1);
}

std::vector<std::string> read_lines(const std::string& path)
{
    std::vector<std::string> lines;
    std::ifstream in(path);
    if (!in) {
        check(false, "open " + path);
        return lines;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }
    return lines;
}

// Body rows (header row excluded) of the first table under `heading`.
std::vector<std::vector<std::string>> table_rows(const std::vector<std::string>& lines,
                                                 const std::string& heading, std::size_t columns)
{
    std::vector<std::vector<std::string>> rows;
    bool in_section = false;
    bool header_seen = false;
    for (const auto& line : lines) {
        if (line.rfind("## ", 0) == 0) {
            in_section = line == heading;
            continue;
        }
        if (!in_section || line.rfind("| ", 0) != 0) {
            continue;
        }
        if (!header_seen) {
            header_seen = true;
            continue;
        }
        std::vector<std::string> cells;
        std::size_t start = 1;
        for (std::size_t bar = line.find('|', start); bar != std::string::npos;
             bar = line.find('|', start)) {
            cells.push_back(trim(line.substr(start, bar - start)));
            start = bar + 1;
        }
        check(cells.size() == columns,
              "row under '" + heading + "' has " + std::to_string(columns) + " cells: " + line);
        if (cells.size() == columns) {
            rows.push_back(std::move(cells));
        }
    }
    check(header_seen, "table found under '" + heading + "'");
    return rows;
}

// Global-trading-state names appearing in a table cell.
std::set<std::string> state_tokens(const std::string& cell)
{
    std::set<std::string> out;
    std::string token;
    const auto flush = [&] {
        for (const S s : d::all_global_trading_states) {
            if (token == d::to_string(s)) {
                out.insert(token);
            }
        }
        token.clear();
    };
    for (const char ch : cell) {
        if ((ch >= 'A' && ch <= 'Z') || ch == '_') {
            token.push_back(ch);
        } else {
            flush();
        }
    }
    flush();
    return out;
}

std::set<std::string> names(const std::vector<S>& states)
{
    std::set<std::string> out;
    for (const S s : states) {
        out.insert(name(s));
    }
    return out;
}

bool contains(const std::string& haystack, std::string_view needle)
{
    return haystack.find(needle) != std::string::npos;
}

void test_state_parity(const std::vector<std::string>& lines)
{
    bool banner = false;
    for (const auto& line : lines) {
        banner = banner || line == "**LIMITED_LIVE and LIVE are future modes. They are not "
                                   "implemented and not";
    }
    check(banner, "document banner: LIMITED_LIVE and LIVE not implemented, not authorized");

    const auto rows = table_rows(lines, "## 1. States", 3);
    check(rows.size() == d::all_global_trading_states.size(), "document lists 11 trading states");
    bool same = rows.size() == d::all_global_trading_states.size();
    for (std::size_t i = 0; same && i < rows.size(); ++i) {
        const S s = d::all_global_trading_states[i];
        same = rows[i][0] == "`" + name(s) + "`" &&
               (rows[i][2] == "Future only") == d::is_future_unauthorized(s) &&
               contains(rows[i][1], "Future:") == d::is_future_unauthorized(s);
    }
    check(same, "state names, order, and future-only rows equal the document");

    std::set<std::string> event_names;
    for (const E e : d::all_trading_events) {
        event_names.insert(name(e));
    }
    check(event_names.size() == d::all_trading_events.size() && !event_names.count("INVALID"),
          "event names are distinct and defined");
    std::set<std::string> cause_names;
    for (const Cause c : d::all_fail_closed_causes) {
        cause_names.insert(name(c));
    }
    check(cause_names.size() == d::all_fail_closed_causes.size() && !cause_names.count("INVALID"),
          "cause names are distinct and defined");
}

// ---------------------------------------------------------------------------
// Section 2 transition rows against the document
// ---------------------------------------------------------------------------

struct RowCase {
    Cfg from;
    std::vector<std::function<d::TradingInput()>> steps;
    S expected;
    std::optional<Reason> last_reason;  // Set when the last step must be rejected.
    bool exit_requested;
};

enum class FromKind : std::uint8_t { LISTED, PROCESS_START, ANY };

struct RowSpec {
    FromKind from_kind;
    std::vector<S> doc_from;  // LISTED only.
    std::vector<S> doc_to;    // Empty when To is "(exit)".
    std::vector<RowCase> cases;
};

std::function<d::TradingInput()> s_(E e)
{
    return [e] { return sig(e); };
}
std::function<d::TradingInput()> op_(E e)
{
    return [e] { return oper(e); };
}
std::function<d::TradingInput()> enable_(S s)
{
    return [s] { return enable(s); };
}
std::function<d::TradingInput()> change_(S s)
{
    return [s] { return mode_change(s); };
}
std::function<d::TradingInput()> recover_(bool cleared)
{
    return [cleared] { return recover(cleared); };
}
std::function<d::TradingInput()> trig_(Cause c)
{
    return [c] { return trig(c); };
}

std::vector<Cause> halting_causes()
{
    std::vector<Cause> out;
    for (const Cause c : d::all_fail_closed_causes) {
        if (!d::disables(c)) {
            out.push_back(c);
        }
    }
    return out;
}

// One entry per row of trading-state-machine.md section 2, in document order.
// Rows that enter a future mode are tested as rejections (the request fails
// closed to HALTED); rows that start from a future mode have no reachable
// From state.
std::vector<RowSpec> documented_rows()
{
    const auto fut = Reason::FUTURE_MODE_NOT_AUTHORIZED;
    const auto ok = [](Cfg from, std::vector<std::function<d::TradingInput()>> steps, S to) {
        return RowCase{from, std::move(steps), to, std::nullopt, false};
    };
    const auto rejected = [fut](Cfg from, std::vector<std::function<d::TradingInput()>> steps) {
        return RowCase{from, std::move(steps), S::HALTED, fut, false};
    };

    std::vector<RowCase> halt_cases;
    for (const Cfg from : {Cfg::PAPER, Cfg::SHADOW}) {
        for (const Cause c : halting_causes()) {
            halt_cases.push_back(ok(from, {trig_(c)}, S::HALTED));
        }
    }
    std::vector<RowCase> hard_stop_cases;
    for (const Cfg from : all_cfgs) {
        hard_stop_cases.push_back(ok(from, {op_(E::OPERATOR_HARD_STOP)}, S::DISABLED));
    }

    return {
        {FromKind::PROCESS_START, {}, {S::BOOT}, {}},
        {FromKind::LISTED,
         {S::BOOT},
         {S::SELF_TEST},
         {ok(Cfg::BOOT_MD, {s_(E::CONFIG_LOADED)}, S::SELF_TEST),
          ok(Cfg::BOOT_REPLAY, {s_(E::CONFIG_LOADED)}, S::SELF_TEST)}},
        {FromKind::LISTED,
         {S::BOOT},
         {S::DISABLED},
         {ok(Cfg::BOOT_MD, {s_(E::BOOT_FAILED)}, S::DISABLED),
          ok(Cfg::BOOT_REPLAY, {s_(E::BOOT_FAILED)}, S::DISABLED)}},
        {FromKind::LISTED,
         {S::SELF_TEST},
         {S::DATA_WARMUP},
         {ok(Cfg::SELF_TEST_MD, {s_(E::SELF_TESTS_PASSED)}, S::DATA_WARMUP)}},
        {FromKind::LISTED,
         {S::SELF_TEST},
         {S::REPLAY},
         {ok(Cfg::SELF_TEST_REPLAY, {s_(E::SELF_TESTS_PASSED)}, S::REPLAY)}},
        {FromKind::LISTED,
         {S::SELF_TEST},
         {S::DISABLED},
         {ok(Cfg::SELF_TEST_MD, {s_(E::SELF_TEST_FAILED)}, S::DISABLED),
          ok(Cfg::SELF_TEST_REPLAY, {s_(E::SELF_TEST_FAILED)}, S::DISABLED)}},
        {FromKind::LISTED,
         {S::DATA_WARMUP},
         {S::RECONCILING},
         {ok(Cfg::DATA_WARMUP, {s_(E::WARMUP_COMPLETE)}, S::RECONCILING)}},
        {FromKind::LISTED,
         {S::RECONCILING},
         {S::PAPER, S::SHADOW},
         {ok(Cfg::RECONCILING, {s_(E::RECONCILIATION_MATCH), enable_(S::PAPER)}, S::PAPER),
          ok(Cfg::RECONCILING, {s_(E::RECONCILIATION_MATCH), enable_(S::SHADOW)}, S::SHADOW)}},
        {FromKind::LISTED,
         {S::RECONCILING},
         {S::LIMITED_LIVE},
         {rejected(Cfg::RECONCILING, {s_(E::RECONCILIATION_MATCH), enable_(S::LIMITED_LIVE)}),
          rejected(Cfg::RECONCILING_MATCHED, {enable_(S::LIMITED_LIVE)})}},
        {FromKind::LISTED,
         {S::RECONCILING},
         {S::HALTED},
         {ok(Cfg::RECONCILING, {s_(E::RECONCILIATION_MISMATCH)}, S::HALTED),
          ok(Cfg::RECONCILING, {s_(E::RECONCILIATION_UNAVAILABLE)}, S::HALTED),
          ok(Cfg::RECONCILING_MATCHED, {s_(E::RECONCILIATION_MISMATCH)}, S::HALTED),
          ok(Cfg::RECONCILING_MATCHED, {s_(E::RECONCILIATION_UNAVAILABLE)}, S::HALTED)}},
        {FromKind::LISTED,
         {S::PAPER},
         {S::SHADOW},
         {ok(Cfg::PAPER, {change_(S::SHADOW)}, S::SHADOW)}},
        {FromKind::LISTED,
         {S::SHADOW},
         {S::LIMITED_LIVE},
         {rejected(Cfg::SHADOW, {change_(S::LIMITED_LIVE)})}},
        // LIMITED_LIVE -> LIVE: no reachable From; LIVE cannot be requested.
        {FromKind::LISTED,
         {S::LIMITED_LIVE},
         {S::LIVE},
         {rejected(Cfg::PAPER, {change_(S::LIVE)}), rejected(Cfg::SHADOW, {change_(S::LIVE)}),
          rejected(Cfg::RECONCILING_MATCHED, {enable_(S::LIVE)})}},
        {FromKind::LISTED,
         {S::PAPER, S::SHADOW, S::LIMITED_LIVE, S::LIVE},
         {S::HALTED},
         halt_cases},
        // LIVE -> LIMITED_LIVE: no reachable From; LIMITED_LIVE cannot be
        // requested from PAPER either.
        {FromKind::LISTED,
         {S::LIVE},
         {S::LIMITED_LIVE},
         {rejected(Cfg::PAPER, {change_(S::LIMITED_LIVE)})}},
        {FromKind::LISTED,
         {S::HALTED},
         {S::RECONCILING},
         {ok(Cfg::HALTED, {recover_(true)}, S::RECONCILING)}},
        {FromKind::LISTED,
         {S::HALTED},
         {S::DISABLED},
         {ok(Cfg::HALTED, {s_(E::UNRECOVERABLE_FAULT)}, S::DISABLED),
          ok(Cfg::HALTED, {op_(E::OPERATOR_HARD_STOP)}, S::DISABLED)}},
        {FromKind::LISTED,
         {S::REPLAY},
         {S::DISABLED},
         {ok(Cfg::REPLAY, {s_(E::REPLAY_COMPLETE)}, S::DISABLED),
          ok(Cfg::REPLAY, {s_(E::REPLAY_ERROR)}, S::DISABLED)}},
        {FromKind::ANY, {}, {S::DISABLED}, hard_stop_cases},
        {FromKind::LISTED,
         {S::DISABLED},
         {},
         {RowCase{Cfg::DISABLED, {op_(E::OPERATOR_SHUTDOWN)}, S::DISABLED, std::nullopt, true}}},
    };
}

void test_documented_rows(const std::vector<std::string>& lines)
{
    const auto doc_rows = table_rows(lines, "## 2. Transitions", 4);
    const auto specs = documented_rows();
    check(doc_rows.size() == 20, "transition table documents 20 rows");
    check(doc_rows.size() == specs.size(), "one test row spec per documented row");

    const std::size_t n = std::min(doc_rows.size(), specs.size());
    for (std::size_t i = 0; i < n; ++i) {
        const auto& doc = doc_rows[i];
        const auto& spec = specs[i];
        const std::string label =
            "row " + std::to_string(i + 1) + " (" + doc[0] + " -> " + doc[1] + ")";

        // From column.
        switch (spec.from_kind) {
        case FromKind::PROCESS_START:
            check(doc[0] == "(process start)", label + ": From is '(process start)'");
            break;
        case FromKind::ANY:
            check(doc[0] == "Any", label + ": From is 'Any'");
            break;
        case FromKind::LISTED:
            check(state_tokens(doc[0]) == names(spec.doc_from),
                  label + ": From states match the document");
            break;
        }
        // To column.
        if (spec.doc_to.empty()) {
            check(doc[1] == "(exit)", label + ": To is '(exit)'");
        } else {
            check(state_tokens(doc[1]) == names(spec.doc_to),
                  label + ": To states match the document");
        }

        // A row entering a future mode is marked future-only in the document
        // or starts from a future mode itself.
        bool enters_future = false;
        for (const S s : spec.doc_to) {
            enters_future = enters_future || d::is_future_unauthorized(s);
        }
        bool from_future_only = !spec.doc_from.empty();
        for (const S s : spec.doc_from) {
            from_future_only = from_future_only && d::is_future_unauthorized(s);
        }
        if (enters_future) {
            check(contains(doc[3], "Future only") || from_future_only,
                  label + ": entry into a future mode is marked future-only");
        }

        // Every reachable From state has a case; every case starts from a
        // listed From state. Rows from a future mode have no reachable From
        // state; their cases show the target cannot be requested elsewhere.
        for (const S s : spec.doc_from) {
            if (d::is_future_unauthorized(s)) {
                continue;
            }
            bool covered = false;
            for (const auto& c : spec.cases) {
                covered = covered || info(c.from).state == s;
            }
            check(covered, label + ": case from " + name(s));
        }
        if (spec.from_kind == FromKind::LISTED && !from_future_only) {
            for (const auto& c : spec.cases) {
                check(names(spec.doc_from).count(name(info(c.from).state)) != 0,
                      label + ": case starts from a listed state");
            }
        }

        if (spec.from_kind == FromKind::PROCESS_START) {
            for (const Mode mode : {Mode::MARKET_DATA, Mode::REPLAY}) {
                check(d::TradingStateMachine::start(mode, tick()).state() == S::BOOT,
                      label + ": start enters BOOT");
            }
        }

        // Execute every case.
        for (const auto& c : spec.cases) {
            auto m = drive(c.from);
            std::optional<d::TradingTransition> last;
            bool earlier_applied = true;
            for (std::size_t k = 0; k < c.steps.size(); ++k) {
                last = m.apply(c.steps[k]());
                if (k + 1 < c.steps.size()) {
                    earlier_applied = earlier_applied && last->outcome == Outcome::APPLIED;
                }
            }
            const Outcome want_outcome = c.last_reason ? Outcome::INVALID : Outcome::APPLIED;
            const bool ok = last && earlier_applied && last->outcome == want_outcome &&
                            last->invalid_reason == c.last_reason && last->to == c.expected &&
                            m.state() == c.expected && last->exit_requested == c.exit_requested;
            check(ok, label + ": " + info(c.from).label + " -> " + name(c.expected) +
                          (c.last_reason ? " (rejected)" : ""));
            if (!ok && last) {
                std::fprintf(stderr, "      got %s outcome %s\n", name(m.state()).c_str(),
                             std::string{d::to_string(last->outcome)}.c_str());
            }
        }
    }

    const auto forbidden = std::find_if(lines.begin(), lines.end(), [](const std::string& l) {
        return l.rfind("Forbidden: any transition into LIMITED_LIVE or LIVE", 0) == 0;
    });
    check(forbidden != lines.end(), "document states the forbidden transitions");
    const auto replay_rule = std::find_if(lines.begin(), lines.end(), [](const std::string& l) {
        return l.rfind("REPLAY rule (resolved by TPLAT-002): REPLAY ends only in DISABLED.", 0) ==
               0;
    });
    check(replay_rule != lines.end(), "document states the REPLAY rule");
}

// ---------------------------------------------------------------------------
// Section 3 fail-closed triggers against the document
// ---------------------------------------------------------------------------

struct TriggerSpec {
    std::string condition_keyword;
    std::vector<S> doc_targets;
    std::vector<Cause> causes;  // Each maps to HALTED or DISABLED per disables().
};

void test_fail_closed_triggers(const std::vector<std::string>& lines)
{
    const std::vector<TriggerSpec> specs{
        {"Stale or invalid market data", {S::HALTED}, {Cause::MARKET_DATA_INVALID}},
        {"Audit journal write failure",
         {S::HALTED, S::DISABLED},
         {Cause::JOURNAL_WRITE_FAILURE, Cause::JOURNAL_WRITE_FAILURE_PERSISTENT}},
        {"Time uncertainty", {S::HALTED}, {Cause::TIME_UNRELIABLE}},
        {"Execution disconnect", {S::HALTED, S::RECONCILING}, {Cause::EXECUTION_DISCONNECT}},
        {"Any order in unknown state", {S::HALTED}, {Cause::ORDER_STATE_UNKNOWN}},
        {"Config checksum/version mismatch", {S::DISABLED}, {Cause::CONFIG_MISMATCH}},
        {"Process restart", {S::BOOT}, {}},
        {"Reconciliation mismatch", {S::HALTED}, {Cause::RECONCILIATION_MISMATCH}},
        {"Kill switch", {S::HALTED}, {Cause::KILL_SWITCH}},
        {"Invalid order-state transition", {S::HALTED}, {Cause::INVALID_ORDER_TRANSITION}},
    };
    const auto rows = table_rows(lines, "## 3. Fail-closed triggers", 2);
    check(rows.size() == 10, "fail-closed trigger table documents 10 rows");
    check(rows.size() == specs.size(), "one test spec per documented trigger");

    std::multiset<Cause> covered;
    const std::size_t n = std::min(rows.size(), specs.size());
    for (std::size_t i = 0; i < n; ++i) {
        const auto& spec = specs[i];
        const std::string label = "trigger row " + std::to_string(i + 1) + " (" + rows[i][0] + ")";
        check(rows[i][0].rfind(spec.condition_keyword, 0) == 0, label + ": condition matches");
        check(state_tokens(rows[i][1]) == names(spec.doc_targets),
              label + ": target states match the document");

        for (const Cause c : spec.causes) {
            covered.insert(c);
            const S target = d::disables(c) ? S::DISABLED : S::HALTED;
            check(std::find(spec.doc_targets.begin(), spec.doc_targets.end(), target) !=
                      spec.doc_targets.end(),
                  label + ": " + name(c) + " target is documented");
            for (const Cfg from : {Cfg::PAPER, Cfg::SHADOW}) {
                auto m = drive(from);
                const auto t = m.apply(trig(c));
                check(t.outcome == Outcome::APPLIED && t.to == target && m.state() == target,
                      label + ": " + info(from).label + " " + name(c) + " -> " + name(target));
            }
        }
    }
    check(covered.size() == d::all_fail_closed_causes.size() &&
              std::set<Cause>(covered.begin(), covered.end()).size() == covered.size(),
          "every cause appears in exactly one documented trigger row");

    // Row 4: execution disconnect -> HALTED -> RECONCILING after human action.
    {
        auto m = drive(Cfg::PAPER);
        step(m, trig(Cause::EXECUTION_DISCONNECT), "disconnect halts");
        step(m, recover(true), "operator recovery");
        check(m.state() == S::RECONCILING, "disconnect: HALTED -> RECONCILING after human action");
    }
    // Row 7: process restart -> BOOT, never direct to trading.
    {
        const auto m = drive(Cfg::SHADOW);
        const auto restarted = d::TradingStateMachine::start(m.startup_mode(), tick());
        check(restarted.state() == S::BOOT, "restart from SHADOW enters BOOT");
    }
    // Row 8 also applies to the RECONCILING state (section 2).
    {
        auto m = drive(Cfg::RECONCILING);
        step(m, sig(E::RECONCILIATION_MISMATCH), "mismatch while reconciling");
        check(m.state() == S::HALTED, "reconciliation mismatch in RECONCILING -> HALTED");
    }
    // Causes whose target is DISABLED apply from every state.
    for (const Cfg from : all_cfgs) {
        for (const Cause c : d::all_fail_closed_causes) {
            if (!d::disables(c)) {
                continue;
            }
            auto m = drive(from);
            const auto t = m.apply(trig(c));
            check(t.outcome == Outcome::APPLIED && m.state() == S::DISABLED,
                  std::string{info(from).label} + ": " + name(c) + " -> DISABLED");
        }
    }
}

// ---------------------------------------------------------------------------
// Every (configuration, input) pair against the oracle
// ---------------------------------------------------------------------------

void test_state_event_matrix()
{
    const auto inputs = well_formed_inputs();
    int applied = 0;
    int invalid = 0;
    for (const Cfg c : all_cfgs) {
        for (const auto& in : inputs) {
            const auto want =
                check_against_oracle(c, in, std::string{info(c).label} + " x " + describe(in));
            (want.outcome == Outcome::APPLIED ? applied : invalid) += 1;
        }
    }
    const int total = static_cast<int>(all_cfgs.size() * inputs.size());
    check(applied + invalid == total, "matrix covers every configuration and input");
    std::printf("  matrix: %d configurations x %d inputs = %d pairs (%d applied, %d invalid)\n",
                static_cast<int>(all_cfgs.size()), static_cast<int>(inputs.size()), total, applied,
                invalid);

    // An undefined startup mode cannot pass the self-test exits.
    auto m = d::TradingStateMachine::start(static_cast<Mode>(2), tick());
    step(m, sig(E::CONFIG_LOADED), "config loaded (undefined startup mode)");
    const auto t = m.apply(sig(E::SELF_TESTS_PASSED));
    check(t.outcome == Outcome::INVALID && t.invalid_reason == Reason::UNKNOWN_STARTUP_MODE &&
              m.state() == S::DISABLED,
          "undefined startup mode: self-tests passed fails closed to DISABLED");
}

void test_malformed_inputs()
{
    for (const Cfg c : all_cfgs) {
        for (const auto& [in, what] : malformed_inputs()) {
            const std::string label = std::string{info(c).label} + " x malformed: " + what;
            check(!oracle_well_formed(in), label + ": oracle agrees it is malformed");
            const auto want = check_against_oracle(c, in, label);
            check(want.reason == Reason::MALFORMED_INPUT, label + ": reason MALFORMED_INPUT");
        }
    }
}

// ---------------------------------------------------------------------------
// Scenarios named by the ticket
// ---------------------------------------------------------------------------

void test_startup_progression()
{
    for (const S mode : {S::PAPER, S::SHADOW}) {
        auto m = d::TradingStateMachine::start(Mode::MARKET_DATA, tick());
        const std::vector<std::pair<d::TradingInput, S>> path{
            {sig(E::CONFIG_LOADED), S::SELF_TEST},
            {sig(E::SELF_TESTS_PASSED), S::DATA_WARMUP},
            {sig(E::WARMUP_COMPLETE), S::RECONCILING},
            {sig(E::RECONCILIATION_MATCH), S::RECONCILING},
            {enable(mode), mode},
        };
        S from = S::BOOT;
        for (const auto& [in, to] : path) {
            const auto t = m.apply(in);
            check(t.outcome == Outcome::APPLIED && t.from == from && t.to == to && m.state() == to,
                  "start-up to " + name(mode) + ": " + name(from) + " -> " + name(to));
            from = to;
        }
    }

    // Warm-up never skips reconciliation, and MATCH alone is not an enable.
    {
        auto m = drive(Cfg::DATA_WARMUP);
        const auto t = m.apply(enable(S::PAPER));
        check(t.outcome == Outcome::INVALID && m.state() == S::DISABLED,
              "human enable during warm-up fails closed");
    }
    {
        auto m = drive(Cfg::RECONCILING);
        step(m, sig(E::RECONCILIATION_MATCH), "match");
        check(m.state() == S::RECONCILING && m.reconciliation_matched(),
              "MATCH without human enable stays in RECONCILING");
    }
    // PAPER -> SHADOW by operator.
    {
        auto m = drive(Cfg::PAPER);
        step(m, mode_change(S::SHADOW), "PAPER -> SHADOW");
        check(m.state() == S::SHADOW, "operator mode change PAPER -> SHADOW");
    }
}

// Breadth-first search over every configuration reachable from start() with
// every well-formed and malformed input. Key: state, MATCH flag, exit flag.
using Key = std::tuple<S, bool, bool>;

Key key_of(const d::TradingStateMachine& m)
{
    return {m.state(), m.reconciliation_matched(), m.exit_requested()};
}

struct Reachability {
    std::set<S> states;
    int transitions = 0;
    bool future_entered = false;
    bool unauthorised_enable = false;  // Applied entry into PAPER/SHADOW without an operator.
    bool unauthorised_exit = false;    // Leaving HALTED other than as the table allows.
    bool replay_escape = false;        // REPLAY left for a state other than DISABLED.
};

Reachability explore(Mode mode)
{
    std::vector<d::TradingInput> inputs = well_formed_inputs();
    for (const auto& [in, what] : malformed_inputs()) {
        (void)what;
        inputs.push_back(in);
    }
    Reachability r;
    std::set<Key> seen;
    std::vector<d::TradingStateMachine> queue{d::TradingStateMachine::start(mode, tick())};
    seen.insert(key_of(queue.front()));
    for (std::size_t head = 0; head < queue.size(); ++head) {
        const auto current = queue[head];
        r.states.insert(current.state());
        for (const auto& in : inputs) {
            auto next = current;
            const auto t = next.apply(in);
            ++r.transitions;
            r.future_entered = r.future_entered || d::is_future_unauthorized(t.to);
            if (t.outcome == Outcome::APPLIED && t.from != t.to &&
                (t.to == S::PAPER || t.to == S::SHADOW)) {
                r.unauthorised_enable =
                    r.unauthorised_enable || !in.operator_id || !in.operator_id->is_valid();
            }
            if (t.from == S::HALTED && t.to != S::HALTED && t.to != S::DISABLED) {
                r.unauthorised_exit = r.unauthorised_exit || t.to != S::RECONCILING ||
                                      in.event != E::OPERATOR_RECOVERY || !in.cause_cleared;
            }
            if (t.from == S::REPLAY && t.to != S::REPLAY) {
                r.replay_escape = r.replay_escape || t.to != S::DISABLED;
            }
            if (seen.insert(key_of(next)).second) {
                queue.push_back(next);
            }
        }
    }
    return r;
}

void test_no_live_path()
{
    const auto market = explore(Mode::MARKET_DATA);
    const auto replay = explore(Mode::REPLAY);
    for (const auto* r : {&market, &replay}) {
        check(!r->future_entered, "no transition enters LIMITED_LIVE or LIVE");
        check(r->states.count(S::LIMITED_LIVE) == 0 && r->states.count(S::LIVE) == 0,
              "LIMITED_LIVE and LIVE are unreachable");
        check(!r->unauthorised_enable, "every entry into PAPER/SHADOW carries an operator");
        check(!r->unauthorised_exit,
              "HALTED is left only by operator recovery (cause cleared) or to DISABLED");
        check(!r->replay_escape, "REPLAY is left only to DISABLED");
    }
    check(market.states == std::set<S>{S::BOOT, S::SELF_TEST, S::DATA_WARMUP, S::RECONCILING,
                                       S::PAPER, S::SHADOW, S::HALTED, S::DISABLED},
          "market-data start reaches exactly the eight non-replay authorized states");
    check(replay.states == std::set<S>{S::BOOT, S::SELF_TEST, S::REPLAY, S::DISABLED},
          "replay start reaches only BOOT, SELF_TEST, REPLAY, DISABLED");
    std::printf("  reachability: %d transitions explored (market data), %d (replay)\n",
                market.transitions, replay.transitions);

    // A request for a future mode is rejected from every configuration.
    for (const Cfg c : all_cfgs) {
        for (const S future : {S::LIMITED_LIVE, S::LIVE}) {
            for (const E e : {E::HUMAN_ENABLE, E::OPERATOR_MODE_CHANGE}) {
                auto m = drive(c);
                const auto t = m.apply(request(e, future));
                check(t.outcome == Outcome::INVALID &&
                          t.invalid_reason == Reason::FUTURE_MODE_NOT_AUTHORIZED &&
                          !d::is_future_unauthorized(m.state()),
                      std::string{info(c).label} + " x " + name(e) + "(" + name(future) +
                          "): rejected");
            }
        }
    }
}

void test_replay_rule()
{
    // Every input in REPLAY ends in DISABLED: completion and error are
    // applied, anything else fails closed there too.
    for (const auto& in : well_formed_inputs()) {
        auto m = drive(Cfg::REPLAY);
        const auto t = m.apply(in);
        check(m.state() == S::DISABLED, "REPLAY x " + describe(in) + " -> DISABLED");
        const bool row = in.event == E::REPLAY_COMPLETE || in.event == E::REPLAY_ERROR ||
                         in.event == E::OPERATOR_HARD_STOP ||
                         (in.event == E::FAIL_CLOSED_TRIGGER && d::disables(*in.cause));
        check((t.outcome == Outcome::APPLIED) == row,
              "REPLAY x " + describe(in) + ": applied only for a table row");
    }
    // After replay, leaving DISABLED needs a restart; the new start is BOOT.
    auto m = drive(Cfg::REPLAY);
    step(m, sig(E::REPLAY_COMPLETE), "replay complete");
    step(m, oper(E::OPERATOR_SHUTDOWN), "operator shutdown");
    check(m.exit_requested() && m.state() == S::DISABLED, "replay ends in DISABLED, then exit");
    const auto t = m.apply(enable(S::PAPER));
    check(t.outcome == Outcome::INVALID && m.state() == S::DISABLED,
          "no operating mode is enabled after replay without restart");
}

void test_emergency_halt()
{
    for (const Cfg from : {Cfg::PAPER, Cfg::SHADOW}) {
        for (const Cause c : d::all_fail_closed_causes) {
            auto m = drive(from);
            const auto t = m.apply(trig(c));
            const S want = d::disables(c) ? S::DISABLED : S::HALTED;
            check(t.outcome == Outcome::APPLIED && t.to == want && m.state() == want,
                  std::string{info(from).label} + " " + name(c) + " -> " + name(want));
        }
    }
}

void test_recovery_path()
{
    for (const S mode : {S::PAPER, S::SHADOW}) {
        auto m = drive(Cfg::PAPER);
        step(m, trig(Cause::KILL_SWITCH), "kill switch");
        check(m.state() == S::HALTED, "kill switch halts PAPER");

        // Recovery without the cause cleared fails closed and stays HALTED.
        auto t = m.apply(recover(false));
        check(t.outcome == Outcome::INVALID && t.invalid_reason == Reason::CAUSE_NOT_CLEARED &&
                  m.state() == S::HALTED,
              "recovery with cause not cleared stays HALTED");

        step(m, recover(true), "operator recovery");
        check(m.state() == S::RECONCILING && !m.reconciliation_matched(),
              "recovery enters RECONCILING with no MATCH recorded");

        // Enable before a MATCH fails closed.
        t = m.apply(enable(mode));
        check(t.outcome == Outcome::INVALID &&
                  t.invalid_reason == Reason::RECONCILIATION_MATCH_MISSING &&
                  m.state() == S::HALTED,
              "human enable before MATCH fails closed to HALTED");

        // A MATCH followed by a MISMATCH does not carry over.
        step(m, recover(true), "operator recovery");
        step(m, sig(E::RECONCILIATION_MATCH), "match");
        step(m, sig(E::RECONCILIATION_MISMATCH), "mismatch");
        check(m.state() == S::HALTED && !m.reconciliation_matched(), "mismatch clears the MATCH");
        step(m, recover(true), "operator recovery");
        t = m.apply(enable(mode));
        check(t.invalid_reason == Reason::RECONCILIATION_MATCH_MISSING,
              "an earlier MATCH does not satisfy a later enable");

        step(m, recover(true), "operator recovery");
        step(m, sig(E::RECONCILIATION_MATCH), "match");
        step(m, enable(mode), "human enable");
        check(m.state() == mode && !m.reconciliation_matched(),
              "HALTED -> RECONCILING -> MATCH + human enable -> " + name(mode));
    }
}

void test_shutdown()
{
    auto m = drive(Cfg::DISABLED);
    const auto t = m.apply(oper(E::OPERATOR_SHUTDOWN));
    check(t.outcome == Outcome::APPLIED && t.exit_requested && t.to == S::DISABLED,
          "operator shutdown in DISABLED requests exit");
    const auto after = m.apply(sig(E::CONFIG_LOADED));
    check(after.outcome == Outcome::INVALID && !after.exit_requested && m.state() == S::DISABLED &&
              m.exit_requested(),
          "inputs after shutdown fail closed in DISABLED; exit stays requested");

    auto p = drive(Cfg::PAPER);
    const auto s = p.apply(oper(E::OPERATOR_SHUTDOWN));
    check(s.outcome == Outcome::INVALID && !s.exit_requested && p.state() == S::HALTED,
          "shutdown outside DISABLED is invalid and fails closed");
}

// ---------------------------------------------------------------------------
// Transition record and determinism
// ---------------------------------------------------------------------------

std::vector<d::TradingTransition> run_script()
{
    const d::OperatorId who{7};
    auto m = d::TradingStateMachine::start(Mode::MARKET_DATA, d::Timestamp{100});
    const std::vector<d::TradingInput> script{
        d::TradingInput::signal(E::CONFIG_LOADED, d::Timestamp{110}),
        d::TradingInput::signal(E::SELF_TESTS_PASSED, d::Timestamp{120}),
        d::TradingInput::signal(E::WARMUP_COMPLETE, d::Timestamp{130}),
        d::TradingInput::signal(E::RECONCILIATION_MATCH, d::Timestamp{140}),
        d::TradingInput::mode_request(E::HUMAN_ENABLE, who, S::PAPER, d::Timestamp{150}),
        d::TradingInput::mode_request(E::OPERATOR_MODE_CHANGE, who, S::LIMITED_LIVE,
                                      d::Timestamp{160}),
        d::TradingInput::recovery(who, true, d::Timestamp{170}),
        d::TradingInput::signal(E::RECONCILIATION_MATCH, d::Timestamp{180}),
        d::TradingInput::mode_request(E::HUMAN_ENABLE, who, S::SHADOW, d::Timestamp{190}),
        d::TradingInput::trigger(Cause::TIME_UNRELIABLE, d::Timestamp{200}),
        d::TradingInput::operator_action(E::OPERATOR_HARD_STOP, who, d::Timestamp{210}),
        d::TradingInput::operator_action(E::OPERATOR_SHUTDOWN, who, d::Timestamp{220}),
    };
    std::vector<d::TradingTransition> out;
    for (const auto& in : script) {
        out.push_back(m.apply(in));
    }
    return out;
}

void test_transition_record_and_determinism()
{
    const auto a = run_script();
    const auto b = run_script();
    check(a == b, "same inputs give identical transition records");
    check(a.size() == 12, "script has 12 records");
    if (a.size() != 12) {
        return;
    }
    const std::vector<S> to{S::SELF_TEST, S::DATA_WARMUP, S::RECONCILING, S::RECONCILING,
                            S::PAPER,     S::HALTED,      S::RECONCILING, S::RECONCILING,
                            S::SHADOW,    S::HALTED,      S::DISABLED,    S::DISABLED};
    bool chained = true;
    S from = S::BOOT;
    for (std::size_t i = 0; i < a.size(); ++i) {
        chained = chained && a[i].from == from && a[i].to == to[i];
        from = a[i].to;
    }
    check(chained, "records chain from BOOT through the expected states");
    check(a[5].outcome == Outcome::INVALID &&
              a[5].invalid_reason == Reason::FUTURE_MODE_NOT_AUTHORIZED &&
              a[5].input.requested_mode == S::LIMITED_LIVE && a[5].input.at == d::Timestamp{160},
          "rejected LIMITED_LIVE request is recorded with its input and reason");
    check(a[11].exit_requested && !a[10].exit_requested, "only the shutdown record requests exit");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: trading_state_machine_test <docs directory>\n");
        return 2;
    }
    const auto lines = read_lines(std::string{argv[1]} + "/architecture/trading-state-machine.md");

    test_start_and_restart();
    test_state_parity(lines);
    test_documented_rows(lines);
    test_fail_closed_triggers(lines);
    test_state_event_matrix();
    test_malformed_inputs();
    test_startup_progression();
    test_no_live_path();
    test_replay_rule();
    test_emergency_halt();
    test_recovery_path();
    test_shutdown();
    test_transition_record_and_determinism();

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("trading_state_machine_test: %d checks, %d failures (NDEBUG %s)\n", g_checks,
                g_failures, ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
