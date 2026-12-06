#pragma once

// Operator console (TPLAT-064; operator-procedures.md sections 2, 5, and 6;
// kill-switch-and-recovery.md sections 1-4; system-context.md TB5; Gate 0
// rulings C1, C2, C5).
//
// kill_switch::OperatorConsole is the operator-control plane that
// kill_switch.hpp forward-declares: the only code that can create a
// kill_switch::OperatorAuthority, and the only caller of the runner's
// operator actions. It closes limitation 1 of operator-procedures.md
// section 7 offline: recovery is a tool, not only a procedure. Offline this
// is a structural control, not authentication: whoever holds the console
// acts as the operator, and every action carries the operator's ID.
//
//   status()            The status report (trading state, latch, self-tests,
//                       counters, intents, alerts, and the observability
//                       snapshot with its rejection histogram).
//   emergency_halt()    KillSwitchController::activate_by_operator: cause
//                       KILL_SWITCH, source OPERATOR_COMMAND (Gate 0 C1).
//                       Never refused: halting is always safe (a zero
//                       operator is recorded as absent, a long reason cut).
//   Two-step recovery (section 6; Gate 0 C5):
//   reset_latch()       Step one: KillSwitchController::reset with an
//                       OperatorAuthority granted here for a valid operator
//                       and a reason. Journaled before the latch clears; the
//                       trading state stays HALTED.
//   request_recovery()  Step two: OPERATOR_RECOVERY, HALTED -> RECONCILING.
//                       Before the reset it is refused (CAUSE_NOT_CLEARED)
//                       and the state stays HALTED.
//   reconcile()         Reconciliation; MATCH is journaled.
//   human_enable()      HUMAN_ENABLE into the configured mode (PAPER or
//                       SHADOW). Before MATCH, from HALTED, or for a future
//                       mode it is refused by the state machine and fails
//                       closed.
//   hard_stop()         OPERATOR_HARD_STOP -> DISABLED (leaving needs a
//                       restart to BOOT).
//
// runner::ConsoleSession drives the console and the runner from text
// commands, one per line, for the headless scripted mode and the
// interactive loop of trading_platform_runner (main.cpp, the only file that
// reads or writes anything). The session owns no I/O: it takes a line and
// returns the transcript text. Time moves only by the `advance` command on
// the injected ManualClock (no ambient time).
//
// Commands (tokens separated by spaces; '#' starts a comment line):
//
//   advance <ms>                                 move the clock forward
//   start                                        BOOT -> ... -> DATA_WARMUP
//   tick <instrument> <TRADE|BEST_BID|BEST_ASK> <price> <size>
//   heartbeat
//   reconcile
//   venue <client order ID> ACK                  PAPER venue script: ACK
//   venue <client order ID> FILL <qty> <price>   ACK, then FULL_FILL
//   venue <client order ID> REJECT
//   intent <instrument> <strategy> <BUY|SELL> <qty> <LIMIT <price>|MARKET>
//   disconnect | reconnect                       PAPER venue connection
//   status
//   halt <operator> <reason...>
//   reset <operator> <reason...>
//   recover <operator>
//   enable <operator> <mode>
//   stop <operator>                              hard stop
//   quit
//
// Every member function is noexcept. Not thread-safe.

#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/kill_switch/kill_switch.hpp>
#include <trading_platform/runner/platform_runner.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace trading_platform::kill_switch {

class OperatorConsole {
  public:
    // The runner must outlive the console.
    explicit OperatorConsole(runner::PlatformRunner& runner) noexcept : runner_{&runner} {}

    [[nodiscard]] std::optional<std::string> status() const noexcept;

    [[nodiscard]] std::optional<runner::RunnerError>
    emergency_halt(domain::OperatorId operator_id, std::string_view reason) noexcept;

    [[nodiscard]] std::optional<runner::RunnerError> reset_latch(domain::OperatorId operator_id,
                                                                 std::string_view reason) noexcept;

    [[nodiscard]] std::optional<runner::RunnerError>
    request_recovery(domain::OperatorId operator_id) noexcept;

    [[nodiscard]] std::optional<runner::RunnerError> reconcile() noexcept;

    [[nodiscard]] std::optional<runner::RunnerError>
    human_enable(domain::OperatorId operator_id, domain::GlobalTradingState mode) noexcept;

    [[nodiscard]] std::optional<runner::RunnerError>
    hard_stop(domain::OperatorId operator_id) noexcept;

  private:
    runner::PlatformRunner* runner_;
};

}  // namespace trading_platform::kill_switch

namespace trading_platform::runner {

// Identity of the market events the `tick` command builds.
struct SessionIdentity {
    domain::ProducerId feed;
    domain::ContractId first_event_id;
};

class ConsoleSession {
  public:
    // Everything must outlive the session.
    ConsoleSession(PlatformRunner& runner, kill_switch::OperatorConsole& console,
                   domain::ManualClock& clock, SessionIdentity identity) noexcept
        : runner_{&runner}, console_{&console}, clock_{&clock},
          next_event_{identity.first_event_id.value()}, feed_{identity.feed}
    {
    }

    // Runs one command line and returns its transcript: the line echoed
    // after "> ", then "ok" or "error <reason>" and the trading state (or
    // the status report). Blank and comment lines give nothing.
    [[nodiscard]] std::string execute(std::string_view line) noexcept;

    // Runs every line of a script, in order, until `quit` or the end.
    [[nodiscard]] std::string run_script(std::string_view script) noexcept;

    bool finished() const noexcept { return finished_; }
    // Commands that ended in an error (a parse error or a refusal).
    std::uint64_t errors() const noexcept { return errors_; }
    std::uint64_t commands() const noexcept { return commands_; }

  private:
    std::string dispatch(std::string_view line);

    PlatformRunner* runner_;
    kill_switch::OperatorConsole* console_;
    domain::ManualClock* clock_;
    std::optional<std::uint64_t> next_event_;
    domain::ProducerId feed_;
    std::map<std::uint64_t, std::uint64_t> feed_sequence_;  // Instrument -> last sequence.
    bool finished_ = false;
    std::uint64_t errors_ = 0;
    std::uint64_t commands_ = 0;
};

}  // namespace trading_platform::runner
