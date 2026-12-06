#pragma once

// Global trading state machine (TPLAT-013; trading-state-machine.md sections
// 1-3).
//
// TradingStateMachine holds the process-wide trading state and applies inputs
// to it. Section 2 of trading-state-machine.md is the authoritative transition
// table; every row that starts from a reachable state is implemented in
// evaluate(). Any input that does not match a row, fails a row's guard, or is
// malformed is an invalid transition: it is reported as
// TradingTransitionOutcome::INVALID with a reason, and the machine fails
// closed:
//
//   RECONCILING, PAPER, SHADOW, HALTED            -> HALTED
//   BOOT, SELF_TEST, DATA_WARMUP, REPLAY, DISABLED -> DISABLED
//
// The start-up states and REPLAY go to DISABLED, not HALTED, because HALTED
// leads to RECONCILING and from there to PAPER or SHADOW. That path would skip
// the self-test and warm-up after BOOT, and would let REPLAY reach PAPER or
// SHADOW (section 2, REPLAY rule). DISABLED is left only by restart -> BOOT.
//
// Future modes: the machine stores its state as ReachableTradingState, an
// enumeration without the two future, unauthorized modes. No code in this
// header can produce them, and a request for one is rejected as
// FUTURE_MODE_NOT_AUTHORIZED. Rows of section 2 that start from a future mode
// are therefore not implemented.
//
// Restart: the only way to obtain a machine is start(), which is always in
// BOOT. No function accepts a state to resume from, so a restart never resumes
// a trading state (section 2, first row; section 3).
//
// Every apply() returns a TradingTransition record. Journaling it, raising
// alerts, and acting on it (cancels, process exit) are the caller's job
// (TPLAT-014, TPLAT-040). This header does no I/O and never reads time: every
// input carries the time at which it is applied, taken from an injected Clock.
//
// Nothing here is thread-safe; each instance is used from one thread.

#include <trading_platform/domain/primitives.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace trading_platform::domain {

// Identifies the human operator who took an action. Zero is "not set" and
// makes an operator input malformed.
struct OperatorIdTag;
using OperatorId = Id<OperatorIdTag>;

// ---------------------------------------------------------------------------
// Reachable states
// ---------------------------------------------------------------------------

// The global trading states this implementation can be in: every
// GlobalTradingState except the future, unauthorized modes. Numeric values
// equal the GlobalTradingState values of the same name.
enum class ReachableTradingState : std::uint8_t {
    BOOT = 0,
    SELF_TEST = 1,
    DATA_WARMUP = 2,
    REPLAY = 3,
    PAPER = 4,
    SHADOW = 5,
    HALTED = 8,
    RECONCILING = 9,
    DISABLED = 10,
};

inline constexpr std::array<ReachableTradingState, 9> all_reachable_trading_states{
    ReachableTradingState::BOOT,        ReachableTradingState::SELF_TEST,
    ReachableTradingState::DATA_WARMUP, ReachableTradingState::REPLAY,
    ReachableTradingState::PAPER,       ReachableTradingState::SHADOW,
    ReachableTradingState::HALTED,      ReachableTradingState::RECONCILING,
    ReachableTradingState::DISABLED,
};

constexpr GlobalTradingState to_global(ReachableTradingState v) noexcept
{
    switch (v) {
    case ReachableTradingState::BOOT:
        return GlobalTradingState::BOOT;
    case ReachableTradingState::SELF_TEST:
        return GlobalTradingState::SELF_TEST;
    case ReachableTradingState::DATA_WARMUP:
        return GlobalTradingState::DATA_WARMUP;
    case ReachableTradingState::REPLAY:
        return GlobalTradingState::REPLAY;
    case ReachableTradingState::PAPER:
        return GlobalTradingState::PAPER;
    case ReachableTradingState::SHADOW:
        return GlobalTradingState::SHADOW;
    case ReachableTradingState::HALTED:
        return GlobalTradingState::HALTED;
    case ReachableTradingState::RECONCILING:
        return GlobalTradingState::RECONCILING;
    case ReachableTradingState::DISABLED:
        return GlobalTradingState::DISABLED;
    }
    // Unreachable for valid values; the most restrictive state.
    return GlobalTradingState::DISABLED;
}

namespace detail {

constexpr bool reachable_states_are_authorized() noexcept
{
    for (const ReachableTradingState s : all_reachable_trading_states) {
        const GlobalTradingState g = to_global(s);
        if (is_future_unauthorized(g) ||
            static_cast<std::uint8_t>(g) != static_cast<std::uint8_t>(s)) {
            return false;
        }
    }
    return true;
}

}  // namespace detail

// No reachable state is a future mode (no path to one is compiled).
static_assert(detail::reachable_states_are_authorized());

// ---------------------------------------------------------------------------
// Inputs
// ---------------------------------------------------------------------------

// How the process was started, chosen by the operator before start. It is the
// guard of the two SELF_TEST exits ("Mode != REPLAY" / "Operator selected
// replay") and cannot change after start.
enum class StartupMode : std::uint8_t {
    MARKET_DATA = 0,  // Continue to DATA_WARMUP after the self-tests.
    REPLAY = 1,       // Continue to REPLAY after the self-tests.
};

constexpr std::string_view to_string(StartupMode v) noexcept
{
    switch (v) {
    case StartupMode::MARKET_DATA:
        return "MARKET_DATA";
    case StartupMode::REPLAY:
        return "REPLAY";
    }
    return "INVALID";
}

// Fail-closed conditions of trading-state-machine.md section 3 that arrive as
// FAIL_CLOSED_TRIGGER. Process restart is not a trigger: it is start().
// Numeric values are journaled; never change or reuse them.
enum class FailClosedCause : std::uint8_t {
    MARKET_DATA_INVALID = 0,               // Stale or invalid beyond threshold.
    JOURNAL_WRITE_FAILURE = 1,             // Write failure or disk full.
    JOURNAL_WRITE_FAILURE_PERSISTENT = 2,  // The same, persistent.
    TIME_UNRELIABLE = 3,                   // Clock jump, sync lost, drift.
    EXECUTION_DISCONNECT = 4,
    ORDER_STATE_UNKNOWN = 5,
    CONFIG_MISMATCH = 6,  // Checksum/version differs from the approved record.
    RECONCILIATION_MISMATCH = 7,
    KILL_SWITCH = 8,
    INVALID_ORDER_TRANSITION = 9,
};

inline constexpr std::array<FailClosedCause, 10> all_fail_closed_causes{
    FailClosedCause::MARKET_DATA_INVALID,
    FailClosedCause::JOURNAL_WRITE_FAILURE,
    FailClosedCause::JOURNAL_WRITE_FAILURE_PERSISTENT,
    FailClosedCause::TIME_UNRELIABLE,
    FailClosedCause::EXECUTION_DISCONNECT,
    FailClosedCause::ORDER_STATE_UNKNOWN,
    FailClosedCause::CONFIG_MISMATCH,
    FailClosedCause::RECONCILIATION_MISMATCH,
    FailClosedCause::KILL_SWITCH,
    FailClosedCause::INVALID_ORDER_TRANSITION,
};

constexpr std::string_view to_string(FailClosedCause v) noexcept
{
    switch (v) {
    case FailClosedCause::MARKET_DATA_INVALID:
        return "MARKET_DATA_INVALID";
    case FailClosedCause::JOURNAL_WRITE_FAILURE:
        return "JOURNAL_WRITE_FAILURE";
    case FailClosedCause::JOURNAL_WRITE_FAILURE_PERSISTENT:
        return "JOURNAL_WRITE_FAILURE_PERSISTENT";
    case FailClosedCause::TIME_UNRELIABLE:
        return "TIME_UNRELIABLE";
    case FailClosedCause::EXECUTION_DISCONNECT:
        return "EXECUTION_DISCONNECT";
    case FailClosedCause::ORDER_STATE_UNKNOWN:
        return "ORDER_STATE_UNKNOWN";
    case FailClosedCause::CONFIG_MISMATCH:
        return "CONFIG_MISMATCH";
    case FailClosedCause::RECONCILIATION_MISMATCH:
        return "RECONCILIATION_MISMATCH";
    case FailClosedCause::KILL_SWITCH:
        return "KILL_SWITCH";
    case FailClosedCause::INVALID_ORDER_TRANSITION:
        return "INVALID_ORDER_TRANSITION";
    }
    return "INVALID";
}

// True for the causes whose section 3 target is DISABLED rather than HALTED.
constexpr bool disables(FailClosedCause v) noexcept
{
    return v == FailClosedCause::JOURNAL_WRITE_FAILURE_PERSISTENT ||
           v == FailClosedCause::CONFIG_MISMATCH;
}

// The events of trading-state-machine.md section 2. Numeric values are
// explicit and must never be changed or reused, because transitions are
// journaled.
enum class TradingEvent : std::uint8_t {
    CONFIG_LOADED = 0,         // Build and config loaded; config parsed.
    BOOT_FAILED = 1,           // Config missing/invalid, or journal unopenable.
    SELF_TESTS_PASSED = 2,     // All self-tests pass.
    SELF_TEST_FAILED = 3,      // Any self-test fails.
    WARMUP_COMPLETE = 4,       // Market-data freshness/validity thresholds met.
    RECONCILIATION_MATCH = 5,  // Recorded; the human enable is a separate input.
    RECONCILIATION_MISMATCH = 6,
    RECONCILIATION_UNAVAILABLE = 7,
    HUMAN_ENABLE = 8,          // Operator enables a mode after a MATCH.
    OPERATOR_MODE_CHANGE = 9,  // Operator changes the operating mode.
    FAIL_CLOSED_TRIGGER = 10,  // A section 3 condition, with its cause.
    OPERATOR_RECOVERY = 11,    // Operator requests recovery from HALTED.
    UNRECOVERABLE_FAULT = 12,
    REPLAY_COMPLETE = 13,
    REPLAY_ERROR = 14,
    OPERATOR_HARD_STOP = 15,
    OPERATOR_SHUTDOWN = 16,  // Leave DISABLED: the process exits.
};

inline constexpr std::array<TradingEvent, 17> all_trading_events{
    TradingEvent::CONFIG_LOADED,
    TradingEvent::BOOT_FAILED,
    TradingEvent::SELF_TESTS_PASSED,
    TradingEvent::SELF_TEST_FAILED,
    TradingEvent::WARMUP_COMPLETE,
    TradingEvent::RECONCILIATION_MATCH,
    TradingEvent::RECONCILIATION_MISMATCH,
    TradingEvent::RECONCILIATION_UNAVAILABLE,
    TradingEvent::HUMAN_ENABLE,
    TradingEvent::OPERATOR_MODE_CHANGE,
    TradingEvent::FAIL_CLOSED_TRIGGER,
    TradingEvent::OPERATOR_RECOVERY,
    TradingEvent::UNRECOVERABLE_FAULT,
    TradingEvent::REPLAY_COMPLETE,
    TradingEvent::REPLAY_ERROR,
    TradingEvent::OPERATOR_HARD_STOP,
    TradingEvent::OPERATOR_SHUTDOWN,
};

constexpr std::string_view to_string(TradingEvent v) noexcept
{
    switch (v) {
    case TradingEvent::CONFIG_LOADED:
        return "CONFIG_LOADED";
    case TradingEvent::BOOT_FAILED:
        return "BOOT_FAILED";
    case TradingEvent::SELF_TESTS_PASSED:
        return "SELF_TESTS_PASSED";
    case TradingEvent::SELF_TEST_FAILED:
        return "SELF_TEST_FAILED";
    case TradingEvent::WARMUP_COMPLETE:
        return "WARMUP_COMPLETE";
    case TradingEvent::RECONCILIATION_MATCH:
        return "RECONCILIATION_MATCH";
    case TradingEvent::RECONCILIATION_MISMATCH:
        return "RECONCILIATION_MISMATCH";
    case TradingEvent::RECONCILIATION_UNAVAILABLE:
        return "RECONCILIATION_UNAVAILABLE";
    case TradingEvent::HUMAN_ENABLE:
        return "HUMAN_ENABLE";
    case TradingEvent::OPERATOR_MODE_CHANGE:
        return "OPERATOR_MODE_CHANGE";
    case TradingEvent::FAIL_CLOSED_TRIGGER:
        return "FAIL_CLOSED_TRIGGER";
    case TradingEvent::OPERATOR_RECOVERY:
        return "OPERATOR_RECOVERY";
    case TradingEvent::UNRECOVERABLE_FAULT:
        return "UNRECOVERABLE_FAULT";
    case TradingEvent::REPLAY_COMPLETE:
        return "REPLAY_COMPLETE";
    case TradingEvent::REPLAY_ERROR:
        return "REPLAY_ERROR";
    case TradingEvent::OPERATOR_HARD_STOP:
        return "OPERATOR_HARD_STOP";
    case TradingEvent::OPERATOR_SHUTDOWN:
        return "OPERATOR_SHUTDOWN";
    }
    return "INVALID";
}

// One input to the state machine. Which optional fields are present depends on
// the event; any other combination is malformed (an invalid transition):
//
//   HUMAN_ENABLE, OPERATOR_MODE_CHANGE   operator (valid) and requested_mode
//   OPERATOR_RECOVERY                    operator (valid); cause_cleared is the
//                                        operator's statement that the trigger
//                                        cause is cleared
//   OPERATOR_HARD_STOP, OPERATOR_SHUTDOWN  operator (valid)
//   FAIL_CLOSED_TRIGGER                  cause (a defined value)
//   every other event                    none
//
// cause_cleared must be false except on OPERATOR_RECOVERY. `at` is the time the
// input is applied, from an injected Clock. The state machine records it but
// does not judge time ordering (TPLAT-011 monitor).
struct TradingInput {
    TradingEvent event;
    Timestamp at;
    std::optional<OperatorId> operator_id;
    std::optional<GlobalTradingState> requested_mode;
    std::optional<FailClosedCause> cause;
    bool cause_cleared;

    static constexpr TradingInput signal(TradingEvent event, Timestamp at) noexcept
    {
        return TradingInput{event, at, std::nullopt, std::nullopt, std::nullopt, false};
    }

    static constexpr TradingInput operator_action(TradingEvent event, OperatorId op,
                                                  Timestamp at) noexcept
    {
        return TradingInput{event, at, op, std::nullopt, std::nullopt, false};
    }

    static constexpr TradingInput mode_request(TradingEvent event, OperatorId op,
                                               GlobalTradingState requested, Timestamp at) noexcept
    {
        return TradingInput{event, at, op, requested, std::nullopt, false};
    }

    static constexpr TradingInput recovery(OperatorId op, bool cause_cleared, Timestamp at) noexcept
    {
        return TradingInput{
            TradingEvent::OPERATOR_RECOVERY, at, op, std::nullopt, std::nullopt, cause_cleared};
    }

    static constexpr TradingInput trigger(FailClosedCause cause, Timestamp at) noexcept
    {
        return TradingInput{
            TradingEvent::FAIL_CLOSED_TRIGGER, at, std::nullopt, std::nullopt, cause, false};
    }

    friend constexpr bool operator==(const TradingInput&, const TradingInput&) = default;
};

// ---------------------------------------------------------------------------
// Transition results
// ---------------------------------------------------------------------------

enum class TradingTransitionOutcome : std::uint8_t {
    APPLIED = 0,  // A row of the transition table.
    INVALID = 1,  // Rejected; the machine failed closed (HALTED or DISABLED).
};

constexpr std::string_view to_string(TradingTransitionOutcome v) noexcept
{
    switch (v) {
    case TradingTransitionOutcome::APPLIED:
        return "APPLIED";
    case TradingTransitionOutcome::INVALID:
        return "INVALID";
    }
    return "INVALID_OUTCOME";
}

// Why an input was rejected. Numeric values are journaled; never reuse them.
enum class TradingInvalidReason : std::uint8_t {
    NOT_IN_TABLE = 0,                  // No row for this (state, event).
    MALFORMED_INPUT = 1,               // Optional fields do not match the event.
    FUTURE_MODE_NOT_AUTHORIZED = 2,    // Requested mode is LIMITED_LIVE or LIVE.
    MODE_NOT_ALLOWED = 3,              // Requested mode is not a row's target here.
    RECONCILIATION_MATCH_MISSING = 4,  // Human enable without a recorded MATCH.
    CAUSE_NOT_CLEARED = 5,             // Recovery requested; cause not cleared.
    UNKNOWN_STARTUP_MODE = 6,          // Self-tests passed; startup mode undefined.
};

constexpr std::string_view to_string(TradingInvalidReason v) noexcept
{
    switch (v) {
    case TradingInvalidReason::NOT_IN_TABLE:
        return "NOT_IN_TABLE";
    case TradingInvalidReason::MALFORMED_INPUT:
        return "MALFORMED_INPUT";
    case TradingInvalidReason::FUTURE_MODE_NOT_AUTHORIZED:
        return "FUTURE_MODE_NOT_AUTHORIZED";
    case TradingInvalidReason::MODE_NOT_ALLOWED:
        return "MODE_NOT_ALLOWED";
    case TradingInvalidReason::RECONCILIATION_MATCH_MISSING:
        return "RECONCILIATION_MATCH_MISSING";
    case TradingInvalidReason::CAUSE_NOT_CLEARED:
        return "CAUSE_NOT_CLEARED";
    case TradingInvalidReason::UNKNOWN_STARTUP_MODE:
        return "UNKNOWN_STARTUP_MODE";
    }
    return "INVALID_REASON";
}

// Record of one apply() call, for the journal. exit_requested is true only
// when OPERATOR_SHUTDOWN was applied in DISABLED; the caller then ends the
// process, and leaving DISABLED is a restart into BOOT.
struct TradingTransition {
    GlobalTradingState from;
    GlobalTradingState to;
    TradingInput input;
    TradingTransitionOutcome outcome;
    std::optional<TradingInvalidReason> invalid_reason;
    bool exit_requested;

    friend constexpr bool operator==(const TradingTransition&, const TradingTransition&) = default;
};

// ---------------------------------------------------------------------------
// TradingStateMachine
// ---------------------------------------------------------------------------

class TradingStateMachine {
  public:
    // Process start or restart: always BOOT (section 2, first row). Nothing of
    // a previous run is carried over.
    static constexpr TradingStateMachine start(StartupMode mode, Timestamp started_at) noexcept
    {
        return TradingStateMachine{mode, started_at};
    }

    // Applies one input and returns the transition record. Never fails: an
    // invalid input moves the machine to HALTED or DISABLED.
    [[nodiscard]] constexpr TradingTransition apply(const TradingInput& input) noexcept
    {
        const ReachableTradingState from = state_;
        const Evaluation result = evaluate(input);
        state_ = result.to;
        reconciliation_matched_ = result.reconciliation_matched;
        exit_requested_ = exit_requested_ || result.exit_requested;
        last_transition_at_ = input.at;
        last_event_ = input.event;
        return TradingTransition{to_global(from), to_global(state_), input,
                                 result.outcome,  result.reason,     result.exit_requested};
    }

    constexpr GlobalTradingState state() const noexcept { return to_global(state_); }
    constexpr ReachableTradingState reachable_state() const noexcept { return state_; }
    constexpr StartupMode startup_mode() const noexcept { return startup_mode_; }
    constexpr Timestamp started_at() const noexcept { return started_at_; }
    // started_at() until the first apply().
    constexpr Timestamp last_transition_at() const noexcept { return last_transition_at_; }
    // Empty until the first apply().
    constexpr std::optional<TradingEvent> last_event() const noexcept { return last_event_; }
    // True in RECONCILING after RECONCILIATION_MATCH, until the state changes.
    constexpr bool reconciliation_matched() const noexcept { return reconciliation_matched_; }
    // True once OPERATOR_SHUTDOWN has been applied in DISABLED.
    constexpr bool exit_requested() const noexcept { return exit_requested_; }

    friend constexpr bool operator==(const TradingStateMachine&,
                                     const TradingStateMachine&) = default;

  private:
    constexpr TradingStateMachine(StartupMode mode, Timestamp started_at) noexcept
        : startup_mode_{mode}, started_at_{started_at}, last_transition_at_{started_at}
    {
    }

    struct Evaluation {
        ReachableTradingState to;
        TradingTransitionOutcome outcome;
        std::optional<TradingInvalidReason> reason;
        bool reconciliation_matched;
        bool exit_requested;
    };

    enum class InputShape : std::uint8_t {
        SIGNAL,
        OPERATOR,
        MODE_REQUEST,
        RECOVERY,
        TRIGGER,
        UNKNOWN
    };

    static constexpr InputShape shape_of(TradingEvent event) noexcept
    {
        using E = TradingEvent;
        switch (event) {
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
            return InputShape::SIGNAL;
        case E::OPERATOR_HARD_STOP:
        case E::OPERATOR_SHUTDOWN:
            return InputShape::OPERATOR;
        case E::HUMAN_ENABLE:
        case E::OPERATOR_MODE_CHANGE:
            return InputShape::MODE_REQUEST;
        case E::OPERATOR_RECOVERY:
            return InputShape::RECOVERY;
        case E::FAIL_CLOSED_TRIGGER:
            return InputShape::TRIGGER;
        }
        return InputShape::UNKNOWN;
    }

    static constexpr bool is_defined(FailClosedCause cause) noexcept
    {
        for (const FailClosedCause c : all_fail_closed_causes) {
            if (c == cause) {
                return true;
            }
        }
        return false;
    }

    static constexpr bool is_defined(GlobalTradingState state) noexcept
    {
        for (const GlobalTradingState s : all_global_trading_states) {
            if (s == state) {
                return true;
            }
        }
        return false;
    }

    static constexpr bool is_well_formed(const TradingInput& in) noexcept
    {
        const bool op = in.operator_id.has_value() && in.operator_id->is_valid();
        const bool no_op = !in.operator_id.has_value();
        const bool mode = in.requested_mode.has_value();
        const bool cause = in.cause.has_value();
        switch (shape_of(in.event)) {
        case InputShape::SIGNAL:
            return no_op && !mode && !cause && !in.cause_cleared;
        case InputShape::OPERATOR:
            return op && !mode && !cause && !in.cause_cleared;
        case InputShape::MODE_REQUEST:
            return op && mode && is_defined(*in.requested_mode) && !cause && !in.cause_cleared;
        case InputShape::RECOVERY:
            return op && !mode && !cause;
        case InputShape::TRIGGER:
            return no_op && !mode && cause && is_defined(*in.cause) && !in.cause_cleared;
        case InputShape::UNKNOWN:
            return false;
        }
        return false;
    }

    // The state an invalid input leaves the machine in (see the file comment).
    constexpr ReachableTradingState fail_closed_target() const noexcept
    {
        using S = ReachableTradingState;
        switch (state_) {
        case S::RECONCILING:
        case S::PAPER:
        case S::SHADOW:
        case S::HALTED:
            return S::HALTED;
        case S::BOOT:
        case S::SELF_TEST:
        case S::DATA_WARMUP:
        case S::REPLAY:
        case S::DISABLED:
            return S::DISABLED;
        }
        return S::DISABLED;
    }

    static constexpr Evaluation applied(ReachableTradingState to) noexcept
    {
        return Evaluation{to, TradingTransitionOutcome::APPLIED, std::nullopt, false, false};
    }

    constexpr Evaluation invalid(TradingInvalidReason reason) const noexcept
    {
        return Evaluation{fail_closed_target(), TradingTransitionOutcome::INVALID, reason, false,
                          false};
    }

    // PAPER or SHADOW for a request of that mode; empty for any other value,
    // including the future modes (rejected before this is called).
    static constexpr std::optional<ReachableTradingState>
    operating_mode(GlobalTradingState requested) noexcept
    {
        if (requested == GlobalTradingState::PAPER) {
            return ReachableTradingState::PAPER;
        }
        if (requested == GlobalTradingState::SHADOW) {
            return ReachableTradingState::SHADOW;
        }
        return std::nullopt;
    }

    constexpr Evaluation evaluate(const TradingInput& in) const noexcept
    {
        using E = TradingEvent;
        using S = ReachableTradingState;

        if (!is_well_formed(in)) {
            return invalid(TradingInvalidReason::MALFORMED_INPUT);
        }
        const E e = in.event;

        // No request for a future mode is ever applied, from any state.
        if (in.requested_mode.has_value() && is_future_unauthorized(*in.requested_mode)) {
            return invalid(TradingInvalidReason::FUTURE_MODE_NOT_AUTHORIZED);
        }

        // Any state: operator hard stop.
        if (e == E::OPERATOR_HARD_STOP) {
            return applied(S::DISABLED);
        }

        // Section 3 triggers whose target is DISABLED apply from any state.
        if (e == E::FAIL_CLOSED_TRIGGER && disables(*in.cause)) {
            return applied(S::DISABLED);
        }

        switch (state_) {
        case S::BOOT:
            if (e == E::CONFIG_LOADED) {
                return applied(S::SELF_TEST);
            }
            if (e == E::BOOT_FAILED) {
                return applied(S::DISABLED);
            }
            break;

        case S::SELF_TEST:
            if (e == E::SELF_TESTS_PASSED) {
                if (startup_mode_ == StartupMode::MARKET_DATA) {
                    return applied(S::DATA_WARMUP);
                }
                if (startup_mode_ == StartupMode::REPLAY) {
                    return applied(S::REPLAY);
                }
                return invalid(TradingInvalidReason::UNKNOWN_STARTUP_MODE);
            }
            if (e == E::SELF_TEST_FAILED) {
                return applied(S::DISABLED);
            }
            break;

        case S::DATA_WARMUP:
            // Reconciliation is required after every BOOT: there is no path
            // from warm-up to an operating mode.
            if (e == E::WARMUP_COMPLETE) {
                return applied(S::RECONCILING);
            }
            break;

        case S::RECONCILING:
            if (e == E::RECONCILIATION_MATCH) {
                Evaluation matched = applied(S::RECONCILING);
                matched.reconciliation_matched = true;
                return matched;
            }
            if (e == E::RECONCILIATION_MISMATCH || e == E::RECONCILIATION_UNAVAILABLE) {
                return applied(S::HALTED);
            }
            if (e == E::HUMAN_ENABLE) {
                const auto target = operating_mode(*in.requested_mode);
                if (!target) {
                    return invalid(TradingInvalidReason::MODE_NOT_ALLOWED);
                }
                if (!reconciliation_matched_) {
                    return invalid(TradingInvalidReason::RECONCILIATION_MATCH_MISSING);
                }
                return applied(*target);
            }
            break;

        case S::PAPER:
            if (e == E::OPERATOR_MODE_CHANGE) {
                if (operating_mode(*in.requested_mode) != S::SHADOW) {
                    return invalid(TradingInvalidReason::MODE_NOT_ALLOWED);
                }
                return applied(S::SHADOW);
            }
            if (e == E::FAIL_CLOSED_TRIGGER) {
                return applied(S::HALTED);
            }
            break;

        case S::SHADOW:
            if (e == E::OPERATOR_MODE_CHANGE) {
                // SHADOW's only mode change in the table is to a future mode.
                return invalid(TradingInvalidReason::MODE_NOT_ALLOWED);
            }
            if (e == E::FAIL_CLOSED_TRIGGER) {
                return applied(S::HALTED);
            }
            break;

        case S::HALTED:
            if (e == E::OPERATOR_RECOVERY) {
                if (!in.cause_cleared) {
                    return invalid(TradingInvalidReason::CAUSE_NOT_CLEARED);
                }
                return applied(S::RECONCILING);
            }
            if (e == E::UNRECOVERABLE_FAULT) {
                return applied(S::DISABLED);
            }
            break;

        case S::REPLAY:
            // The only exit from REPLAY.
            if (e == E::REPLAY_COMPLETE || e == E::REPLAY_ERROR) {
                return applied(S::DISABLED);
            }
            break;

        case S::DISABLED:
            if (e == E::OPERATOR_SHUTDOWN) {
                Evaluation shutdown = applied(S::DISABLED);
                shutdown.exit_requested = true;
                return shutdown;
            }
            break;
        }
        return invalid(TradingInvalidReason::NOT_IN_TABLE);
    }

    StartupMode startup_mode_;
    Timestamp started_at_;
    ReachableTradingState state_ = ReachableTradingState::BOOT;
    bool reconciliation_matched_ = false;
    bool exit_requested_ = false;
    Timestamp last_transition_at_;
    std::optional<TradingEvent> last_event_;
};

}  // namespace trading_platform::domain
