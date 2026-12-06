#pragma once

// Kill switch (TPLAT-040; kill-switch-and-recovery.md sections 1-5;
// trading-state-machine.md sections 2-3; rms-invariants.md INV-13;
// rejection-taxonomy.md RMS_KILL_SWITCH; component-boundaries.md sections 2-4).
//
// KillSwitchController owns the kill-switch latch. Orchestration passes
// is_active() to RMS as RiskInputs::kill_switch_active, so once the latch is
// set every new intent is rejected with RMS_KILL_SWITCH (INV-13).
//
// Activation (kill-switch-and-recovery.md section 1). Three sources set the
// latch: an operator command, any fail-closed trigger of
// trading-state-machine.md section 3 (every FailClosedCause), and a
// loss/drawdown breach, which uses the cause KILL_SWITCH. Activation is never
// refused, for any input. Each activation, in this order:
//
//   1. sets the latch (it cannot fail);
//   2. applies FAIL_CLOSED_TRIGGER with the cause to the caller's
//      TradingStateMachine, which goes to HALTED (DISABLED for the disabling
//      causes, and from the start-up states and REPLAY);
//   3. journals the activation (OPERATOR_ACTION for an operator command,
//      ALERT otherwise) and the state transition (TRADING_STATE_TRANSITION);
//   4. sends a cancel through the ExecutionPort for every registered working
//      order not yet cancelled by the kill switch: the PAPER/SHADOW policy of
//      section 1.3. Activation never sends an order, flattening order, or
//      hedge; the controller creates no request, and its only send path is
//      the send gate below, which forwards an RMS-issued request and refuses
//      every request while the latch is set;
//   5. journals an ALERT with the cause, time, working-order count, and
//      cancel results (section 1.6).
//
// Journal failure (section 1.1, INV-14). The latch and the state change come
// before any journal append, so a journal failure never stops the halt. Every
// record that cannot be appended is passed to the SecondarySink, and the
// first JournalFailure is reported; the caller applies its cause to the
// trading state machine (audit::fail_closed_cause; the caller decides whether
// it is persistent).
//
// Re-enable (section 1.7, section 3). Only reset() clears the latch, and it
// requires an OperatorAuthority, which only the operator-control plane
// (OperatorConsole) can create, for a valid OperatorId. reset() journals the
// reset first and clears the latch only once that record is durable. It never
// changes the trading state: the machine stays HALTED (or DISABLED) until the
// existing path HALTED -> OPERATOR_RECOVERY -> RECONCILING ->
// RECONCILIATION_MATCH -> HUMAN_ENABLE. recovery_input() builds the
// OPERATOR_RECOVERY input with cause_cleared equal to "the latch is clear", so
// recovery while the latch is set fails with CAUSE_NOT_CLEARED.
//
// Restart: the latch is not persisted. A new controller starts clear; after a
// restart the trading state machine starts in BOOT and needs reconciliation
// and the human enable before any order (kill-switch-and-recovery.md section 2,
// "Process crash"). The journal keeps the activation as evidence.
//
// Send gate and latch epoch (TPLAT-052; ADR-0003 D9-D11). send() is the only
// production caller of ExecutionPort::submit(); kill_switch_test scans the
// production sources for any other call. The controller keeps a latch epoch,
// which every activation and every reset moves forward (the caller seeds the
// first value from the journal, above every epoch used before). Orchestration
// passes epoch() to RMS as RiskInputs::kill_switch_epoch, and RMS copies it
// into the ExecutionRequest. send() refuses every request while the latch is
// set, and any request whose epoch is not the current one, so a request
// approved before a trip or a reset is never sent: it is journaled as
// BLOCKED_BY_KILL_SWITCH and the caller applies SEND_BLOCKED (RISK_APPROVED ->
// RMS_REJECTED). The check and the submit() call are in one call on one
// thread, so nothing can trip the latch between them. When the epoch cannot
// move forward any more, an activation leaves it as is and reset() is refused
// (EPOCH_EXHAUSTED): the latch then stays set for the controller's life.
//
// In flight (ADR-0003 D11). An order sent through send() is in flight until
// order_acknowledged(). At activation, in-flight orders get their cancel at
// once like every working order, and CancelSummary lists them apart: the
// caller treats them as SEND_OUTCOME_UNKNOWN. The query that settles them is
// TPLAT-053's.
//
// No I/O, no ambient time (the Clock is injected and read once per call), no
// randomness, no threads. Every member function is noexcept; allocation
// failure is reported, never thrown. Not thread-safe: one instance is used
// from one thread.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/execution/execution_port.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace trading_platform::kill_switch {

// ---------------------------------------------------------------------------
// Operator authority (human-only re-enable)
// ---------------------------------------------------------------------------

// The operator-control plane (system-context.md: authenticated operator
// actions). It is declared here and defined in exactly one production place,
// the offline operator console of TPLAT-064
// (include/trading_platform/runner/operator_console.hpp and
// src/platform_runner/operator_console.cpp): kill_switch_test checks that no
// other production file defines it. Its definition is the only code that can
// create an OperatorAuthority.
class OperatorConsole;

// Passkey for reset(): proof that a human operator, through the
// operator-control plane, asked for the reset. It has no public constructor;
// only OperatorConsole can call grant(), and grant() refuses an invalid (zero)
// OperatorId. Offline this is a structural control, not authentication.
class OperatorAuthority {
  public:
    OperatorAuthority() = delete;

    constexpr domain::OperatorId operator_id() const noexcept { return operator_id_; }

  private:
    friend class OperatorConsole;

    explicit constexpr OperatorAuthority(domain::OperatorId id) noexcept : operator_id_{id} {}

    // nullopt unless `id` is valid (non-zero).
    static constexpr std::optional<OperatorAuthority> grant(domain::OperatorId id) noexcept
    {
        if (!id.is_valid()) {
            return std::nullopt;
        }
        return OperatorAuthority{id};
    }

    domain::OperatorId operator_id_;
};

// ---------------------------------------------------------------------------
// Records
// ---------------------------------------------------------------------------

// What set the latch. Numeric values are journaled; never change or reuse
// them.
enum class ActivationSource : std::uint8_t {
    OPERATOR_COMMAND = 0,     // A human operator's kill command (cause KILL_SWITCH).
    FAIL_CLOSED_TRIGGER = 1,  // A trading-state-machine.md section 3 condition.
    LOSS_LIMIT_BREACH = 2,    // Loss/drawdown breach per policy (cause KILL_SWITCH).
};

inline constexpr std::uint8_t activation_source_count = 3;

constexpr std::string_view to_string(ActivationSource v) noexcept
{
    switch (v) {
    case ActivationSource::OPERATOR_COMMAND:
        return "OPERATOR_COMMAND";
    case ActivationSource::FAIL_CLOSED_TRIGGER:
        return "FAIL_CLOSED_TRIGGER";
    case ActivationSource::LOSS_LIMIT_BREACH:
        return "LOSS_LIMIT_BREACH";
    }
    return "INVALID";
}

// What a kill-switch record describes. Numeric values are journaled; never
// change or reuse them.
enum class KillSwitchAction : std::uint8_t {
    ACTIVATED = 0,       // The latch was set (or set again) and the trigger applied.
    CANCEL_SUMMARY = 1,  // The cancels sent for an activation (the operator alert).
    RESET = 2,           // An operator cleared the latch.
};

inline constexpr std::uint8_t kill_switch_action_count = 3;

constexpr std::string_view to_string(KillSwitchAction v) noexcept
{
    switch (v) {
    case KillSwitchAction::ACTIVATED:
        return "ACTIVATED";
    case KillSwitchAction::CANCEL_SUMMARY:
        return "CANCEL_SUMMARY";
    case KillSwitchAction::RESET:
        return "RESET";
    }
    return "INVALID";
}

inline constexpr std::size_t max_reason_bytes = 255;

// One kill-switch record. For RESET, `source` is OPERATOR_COMMAND and `cause`
// is the cause that set the latch; the states are the trading state at the
// reset (unchanged by it).
struct KillSwitchRecord {
    KillSwitchAction action;
    ActivationSource source;
    domain::FailClosedCause cause;
    std::optional<domain::OperatorId> operator_id;  // Present only if valid.
    domain::Timestamp at;
    domain::GlobalTradingState state_before;
    domain::GlobalTradingState state_after;
    std::uint32_t working_orders;  // Registered working orders at `at`.
    std::uint32_t cancels_sent;    // Accepted by the ExecutionPort.
    std::uint32_t cancels_failed;  // Refused by the ExecutionPort.
    std::string reason;            // Operator text; at most max_reason_bytes.

    friend bool operator==(const KillSwitchRecord&, const KillSwitchRecord&) = default;
};

// Payload of a kill-switch record (OPERATOR_ACTION or ALERT). Integers are
// little-endian and fixed width; there is exactly one encoding per record.
//
//   size  field
//   1     payload format version (kill_switch_record_format_version)
//   1     action (u8, KillSwitchAction)
//   1     source (u8, ActivationSource)
//   1     cause (u8, FailClosedCause)
//   1     operator present (0 or 1)
//   8     operator ID (u64; 0 when absent)
//   8     at (i64, ns since epoch)
//   1     state before (u8, GlobalTradingState)
//   1     state after (u8, GlobalTradingState)
//   4     working orders (u32)
//   4     cancels sent (u32)
//   4     cancels failed (u32)
//   1     reason length r (u8)
//   r     reason bytes
inline constexpr std::uint8_t kill_switch_record_format_version = 1;

// The payload above. nullopt for an undefined enumeration value, an operator
// ID that is present but zero, or a reason longer than max_reason_bytes. May
// throw std::bad_alloc.
std::optional<std::vector<std::uint8_t>> encode_kill_switch_record(const KillSwitchRecord& record);

// Reads the payload above back. nullopt for another format version, a short
// or overlong payload, a flag other than 0 or 1, a non-zero value behind an
// absent flag, a present zero operator ID, or an undefined enumeration value.
// May throw std::bad_alloc.
std::optional<KillSwitchRecord> decode_kill_switch_record(std::span<const std::uint8_t> payload);

// Payload of a TRADING_STATE_TRANSITION record written by the kill switch:
// one domain::TradingTransition. audit_api has no encoder for this type yet;
// this one is owned by the kill switch until one exists.
//
//   size  field
//   1     payload format version (trading_transition_format_version)
//   1     from (u8, GlobalTradingState)
//   1     to (u8, GlobalTradingState)
//   1     event (u8, TradingEvent)
//   8     at (i64)
//   1     operator present (0 or 1)
//   8     operator ID (u64; 0 when absent)
//   1     requested mode present (0 or 1)
//   1     requested mode (u8; 0 when absent)
//   1     cause present (0 or 1)
//   1     cause (u8; 0 when absent)
//   1     cause cleared (0 or 1)
//   1     outcome (u8, TradingTransitionOutcome)
//   1     invalid reason present (0 or 1)
//   1     invalid reason (u8; 0 when absent)
//   1     exit requested (0 or 1)
inline constexpr std::uint8_t trading_transition_format_version = 1;
inline constexpr std::size_t trading_transition_payload_bytes = 30;

// The payload above. nullopt for an undefined enumeration value. May throw
// std::bad_alloc.
std::optional<std::vector<std::uint8_t>>
encode_trading_transition(const domain::TradingTransition& transition);

// Reads the payload above back; nullopt on any deviation from it. Pure.
std::optional<domain::TradingTransition>
decode_trading_transition(std::span<const std::uint8_t> payload) noexcept;

// ---------------------------------------------------------------------------
// Blocked sends (TPLAT-052; ADR-0003 D10)
// ---------------------------------------------------------------------------

// Why the send gate refused a request. Numeric values are journaled; never
// change or reuse them.
enum class SendRefusal : std::uint8_t {
    LATCH_SET = 0,       // The latch is set (checked first).
    EPOCH_MISMATCH = 1,  // The latch is clear, but the request's epoch is not the current one.
};

inline constexpr std::uint8_t send_refusal_count = 2;

constexpr std::string_view to_string(SendRefusal v) noexcept
{
    switch (v) {
    case SendRefusal::LATCH_SET:
        return "LATCH_SET";
    case SendRefusal::EPOCH_MISMATCH:
        return "EPOCH_MISMATCH";
    }
    return "INVALID";
}

// One refused request (a BLOCKED_BY_KILL_SWITCH record). The request was not
// sent and never will be.
struct BlockedSendRecord {
    SendRefusal refusal;
    domain::OrderId client_order_id;
    domain::RiskDecisionId decision_id;
    domain::IntentId intent_id;
    domain::KillSwitchEpoch request_epoch;  // Carried by the request.
    domain::KillSwitchEpoch current_epoch;  // The controller's at the refusal.
    domain::Timestamp at;

    friend constexpr bool operator==(const BlockedSendRecord&, const BlockedSendRecord&) = default;
};

// Payload of a BLOCKED_BY_KILL_SWITCH record. Integers are little-endian and
// fixed width; there is exactly one encoding per record.
//
//   size  field
//   1     payload format version (blocked_send_format_version)
//   1     refusal (u8, SendRefusal)
//   8     client order ID (u64)
//   8     decision ID (u64)
//   8     intent ID (u64)
//   8     request epoch (u64)
//   8     current epoch (u64)
//   8     at (i64, ns since epoch)
inline constexpr std::uint8_t blocked_send_format_version = 1;
inline constexpr std::size_t blocked_send_payload_bytes = 50;

// The payload above. nullopt for an undefined refusal, a zero ID or epoch, or
// an EPOCH_MISMATCH record whose two epochs are equal. May throw
// std::bad_alloc.
std::optional<std::vector<std::uint8_t>> encode_blocked_send(const BlockedSendRecord& record);

// Reads the payload above back; nullopt on any deviation from it or from the
// rules of encode_blocked_send(). Pure.
std::optional<BlockedSendRecord>
decode_blocked_send(std::span<const std::uint8_t> payload) noexcept;

// ---------------------------------------------------------------------------
// Secondary sink (kill-switch-and-recovery.md section 1.1)
// ---------------------------------------------------------------------------

// A record the journal did not accept. Exactly one of `record` (OPERATOR_ACTION
// or ALERT), `transition` (TRADING_STATE_TRANSITION), and `blocked`
// (BLOCKED_BY_KILL_SWITCH) is present.
struct EmergencyRecord {
    domain::AuditEventType type;
    domain::Timestamp at;
    std::optional<KillSwitchRecord> record;
    std::optional<domain::TradingTransition> transition;
    std::optional<BlockedSendRecord> blocked;
    audit::JournalFailure failure;

    friend bool operator==(const EmergencyRecord&, const EmergencyRecord&) = default;
};

// Local secondary sink for records the primary journal cannot take. A file
// or console implementation is an adapter (a later ticket); tests use an
// in-memory fake. It must not throw and cannot refuse.
class SecondarySink {
  public:
    virtual ~SecondarySink() = default;

    virtual void record_emergency(const EmergencyRecord& record) noexcept = 0;

  protected:
    SecondarySink() = default;
    SecondarySink(const SecondarySink&) = default;
    SecondarySink(SecondarySink&&) = default;
    SecondarySink& operator=(const SecondarySink&) = default;
    SecondarySink& operator=(SecondarySink&&) = default;
};

// ---------------------------------------------------------------------------
// Results
// ---------------------------------------------------------------------------

// Why a controller call was refused. Numeric values may be journaled or
// reported; never change or reuse them.
enum class KillSwitchError : std::uint8_t {
    INVALID_OPERATOR = 0,     // OperatorId zero.
    INVALID_REASON = 1,       // Reason empty or longer than max_reason_bytes.
    NOT_ACTIVE = 2,           // reset() while the latch is clear.
    JOURNAL_UNAVAILABLE = 3,  // The reset record could not be made durable.
    RESOURCE_EXHAUSTED = 4,   // Allocation failed.
    INVALID_ORDER = 5,        // Client order ID zero.
    DUPLICATE_ORDER = 6,      // The order is already registered.
    UNKNOWN_ORDER = 7,        // The order is not registered.
    KILL_SWITCH_ACTIVE = 8,   // No new working order while the latch is set.
    EPOCH_EXHAUSTED = 9,      // reset() when the epoch cannot move forward (TPLAT-052).
};

inline constexpr std::uint8_t kill_switch_error_count = 10;

constexpr std::string_view to_string(KillSwitchError v) noexcept
{
    switch (v) {
    case KillSwitchError::INVALID_OPERATOR:
        return "INVALID_OPERATOR";
    case KillSwitchError::INVALID_REASON:
        return "INVALID_REASON";
    case KillSwitchError::NOT_ACTIVE:
        return "NOT_ACTIVE";
    case KillSwitchError::JOURNAL_UNAVAILABLE:
        return "JOURNAL_UNAVAILABLE";
    case KillSwitchError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    case KillSwitchError::INVALID_ORDER:
        return "INVALID_ORDER";
    case KillSwitchError::DUPLICATE_ORDER:
        return "DUPLICATE_ORDER";
    case KillSwitchError::UNKNOWN_ORDER:
        return "UNKNOWN_ORDER";
    case KillSwitchError::KILL_SWITCH_ACTIVE:
        return "KILL_SWITCH_ACTIVE";
    case KillSwitchError::EPOCH_EXHAUSTED:
        return "EPOCH_EXHAUSTED";
    }
    return "INVALID";
}

struct CancelFailure {
    domain::OrderId client_order_id;
    execution::ExecutionError error;

    friend constexpr bool operator==(const CancelFailure&, const CancelFailure&) = default;
};

// The cancels of one pass over the registered working orders. The caller
// applies CANCEL_APPROVED and CANCEL_SENT to the order state machine of each
// order in sent_orders (orchestration owns the order state machines).
//
// In-flight orders (sent through send(), not yet acknowledged; ADR-0003 D11)
// are listed apart, in in_flight_sent and in_flight_failures. The caller
// applies SEND_OUTCOME_UNKNOWN to each of them (SUBMISSION_PENDING ->
// SUBMITTED_UNKNOWN), never CANCEL_APPROVED, which has no row from
// SUBMISSION_PENDING; the authoritative query is TPLAT-053's.
struct CancelSummary {
    std::uint32_t working_orders;    // Registered when the pass started.
    std::uint32_t in_flight_orders;  // Of those, in flight when the pass started.
    std::uint32_t sent;              // Accepted by the ExecutionPort in this pass (all orders).
    std::vector<domain::OrderId> sent_orders;  // Acknowledged orders.
    std::vector<CancelFailure> failures;       // Acknowledged orders.
    std::vector<domain::OrderId> in_flight_sent;
    std::vector<CancelFailure> in_flight_failures;
    // True if any list above is incomplete because memory ran out.
    bool lists_truncated;
};

// What send() did (TPLAT-052). Exactly the field named for the status is
// present among refusal, register_error, and port_error.
enum class SendStatus : std::uint8_t {
    SENT = 0,            // Accepted by the port; the order is registered and in flight.
    BLOCKED = 1,         // Refused by the gate (refusal); journaled BLOCKED_BY_KILL_SWITCH.
    NOT_REGISTERED = 2,  // Not registered (register_error); nothing sent.
    PORT_REFUSED = 3,    // Refused by the port (port_error); deregistered, nothing sent.
};

inline constexpr std::uint8_t send_status_count = 4;

constexpr std::string_view to_string(SendStatus v) noexcept
{
    switch (v) {
    case SendStatus::SENT:
        return "SENT";
    case SendStatus::BLOCKED:
        return "BLOCKED";
    case SendStatus::NOT_REGISTERED:
        return "NOT_REGISTERED";
    case SendStatus::PORT_REFUSED:
        return "PORT_REFUSED";
    }
    return "INVALID";
}

// The caller applies SEND_ACCEPTED for SENT and SEND_BLOCKED for BLOCKED; for
// PORT_REFUSED, the port's rule (APPROVAL_EXPIRED on REQUEST_EXPIRED).
struct SendResult {
    SendStatus status;
    std::optional<SendRefusal> refusal;
    std::optional<KillSwitchError> register_error;
    std::optional<execution::ExecutionError> port_error;
    // BLOCKED only: the record could not be made durable and went to the
    // SecondarySink. The request stays refused; the caller applies the
    // failure's cause (audit::fail_closed_cause).
    std::optional<audit::JournalFailure> journal_failure;

    friend constexpr bool operator==(const SendResult&, const SendResult&) = default;
};

// What one activation did. The latch is set and the trigger applied whatever
// else is reported here.
struct ActivationReport {
    bool newly_activated;  // False if the latch was already set.
    ActivationSource source;
    domain::FailClosedCause cause;  // As applied (see activate_on_trigger).
    domain::Timestamp at;
    domain::TradingTransition transition;
    CancelSummary cancels;
    std::uint32_t records_journaled;
    std::uint32_t records_to_secondary;
    // The first journal failure, if any; the caller applies its cause.
    std::optional<audit::JournalFailure> journal_failure;
    // Operator command only: false if the operator ID was zero (recorded as
    // absent), and true if the reason was cut to max_reason_bytes.
    bool operator_recorded;
    bool reason_truncated;
    // True if memory ran out after the trigger was applied; some records or
    // cancels may be missing.
    bool internal_failure;
};

// ---------------------------------------------------------------------------
// KillSwitchController
// ---------------------------------------------------------------------------

class KillSwitchController {
  public:
    // nullopt unless `producer` and `first_epoch` are valid. The journal,
    // port, sink, and clock must outlive the controller. The latch starts
    // clear at `first_epoch`, which the caller takes above every epoch used
    // before (for example, from the journal after a restart).
    static std::optional<KillSwitchController>
    create(audit::JournalWriter& journal, execution::ExecutionPort& port, SecondarySink& sink,
           const domain::Clock& clock, domain::ProducerId producer,
           domain::KillSwitchEpoch first_epoch) noexcept;

    // One latch per controller: no copies.
    KillSwitchController(const KillSwitchController&) = delete;
    KillSwitchController& operator=(const KillSwitchController&) = delete;
    KillSwitchController(KillSwitchController&&) noexcept = default;
    KillSwitchController& operator=(KillSwitchController&&) = delete;
    ~KillSwitchController() = default;

    // The value for RiskInputs::kill_switch_active.
    bool is_active() const noexcept { return active_; }
    // The value for RiskInputs::kill_switch_epoch; always valid.
    domain::KillSwitchEpoch epoch() const noexcept { return epoch_; }
    // True when the epoch cannot move forward: the next activation leaves it
    // as is, and reset() is refused with EPOCH_EXHAUSTED.
    bool epoch_exhausted() const noexcept { return !epoch_.next().has_value(); }
    // Time, cause, and source of the activation that set the latch; empty
    // while the latch is clear.
    std::optional<domain::Timestamp> activated_at() const noexcept { return activated_at_; }
    std::optional<domain::FailClosedCause> cause() const noexcept { return cause_; }
    std::optional<ActivationSource> source() const noexcept { return source_; }

    // An operator's kill command (cause KILL_SWITCH). Never refused: a zero
    // operator ID is recorded as absent and a long reason is cut.
    ActivationReport activate_by_operator(domain::OperatorId operator_id, std::string_view reason,
                                          domain::TradingStateMachine& trading) noexcept;

    // A trading-state-machine.md section 3 condition. An undefined cause value
    // is applied as KILL_SWITCH (fail closed; never refused).
    ActivationReport activate_on_trigger(domain::FailClosedCause cause,
                                         domain::TradingStateMachine& trading) noexcept;

    // A loss/drawdown breach per policy (cause KILL_SWITCH).
    ActivationReport activate_on_loss_breach(domain::TradingStateMachine& trading) noexcept;

    // Sends the cancels not yet sent (for example after a reconnect). Does
    // nothing while the latch is clear.
    CancelSummary request_cancels() noexcept;

    // Clears the latch for an operator (see the header comment). Refused with
    // INVALID_OPERATOR, INVALID_REASON, NOT_ACTIVE, JOURNAL_UNAVAILABLE (the
    // record went to the SecondarySink), or RESOURCE_EXHAUSTED; the latch is
    // then unchanged. `trading` is only read, for the record.
    [[nodiscard]] std::optional<KillSwitchError>
    reset(const OperatorAuthority& authority, std::string_view reason,
          const domain::TradingStateMachine& trading) noexcept;

    // The OPERATOR_RECOVERY input for the trading state machine, at the clock
    // reading: cause_cleared is true exactly when the latch is clear.
    domain::TradingInput recovery_input(domain::OperatorId operator_id) const noexcept;

    // The send gate: refuses the request while the latch is set (LATCH_SET)
    // or when its epoch is not epoch() (EPOCH_MISMATCH), and journals the
    // refusal; otherwise registers the order as working and in flight and
    // submits it. A port refusal deregisters it. See SendResult.
    [[nodiscard]] SendResult send(const domain::ExecutionRequest& request) noexcept;

    // Nothing but a domain::ExecutionRequest can be sent (as for submit()).
    template <typename T>
        requires(!std::is_same_v<std::remove_cvref_t<T>, domain::ExecutionRequest>)
    SendResult send(T&&) = delete;

    // Working orders: an order is registered by send() and deregistered once
    // it is terminal. register_working_order() registers an order the venue
    // already holds (for example, one found working by reconciliation after
    // a restart); it is not in flight. Registration is refused while the
    // latch is set (KILL_SWITCH_ACTIVE): nothing is sent then.
    [[nodiscard]] std::optional<KillSwitchError>
    register_working_order(domain::OrderId client_order_id) noexcept;
    [[nodiscard]] std::optional<KillSwitchError>
    order_terminal(domain::OrderId client_order_id) noexcept;
    // The venue answered for a sent order (an ACK or a fill): it is no longer
    // in flight. UNKNOWN_ORDER if it is not registered; nothing changes for an
    // order not in flight.
    [[nodiscard]] std::optional<KillSwitchError>
    order_acknowledged(domain::OrderId client_order_id) noexcept;
    // The venue rejected a cancel of the order and still holds it working
    // (TPLAT-080; finding F3): its cancel counts as not sent, so the next
    // request_cancels() sends it again. UNKNOWN_ORDER if it is not
    // registered; nothing changes for an order with no cancel sent.
    [[nodiscard]] std::optional<KillSwitchError>
    cancel_rejected(domain::OrderId client_order_id) noexcept;

    std::size_t working_order_count() const noexcept { return working_.size(); }
    // Working orders sent through send() and not yet acknowledged.
    std::size_t in_flight_count() const noexcept { return in_flight_.size(); }
    // Working orders whose kill-switch cancel was accepted by the port.
    std::size_t cancels_sent_count() const noexcept { return cancel_sent_.size(); }

  private:
    KillSwitchController(audit::JournalWriter& journal, execution::ExecutionPort& port,
                         SecondarySink& sink, const domain::Clock& clock,
                         domain::ProducerId producer, domain::KillSwitchEpoch first_epoch) noexcept;

    ActivationReport activate(ActivationSource source, domain::FailClosedCause cause,
                              std::optional<domain::OperatorId> operator_id,
                              std::string_view reason,
                              domain::TradingStateMachine& trading) noexcept;
    void finish_activation(ActivationReport& report, const KillSwitchRecord& activation,
                           domain::AuditEventType activation_type);
    CancelSummary send_cancels();
    CancelSummary empty_summary() const noexcept;
    // Appends one record; on failure passes it to the sink. True if durable.
    bool journal_record(domain::AuditEventType type, const KillSwitchRecord& record,
                        ActivationReport* report);
    bool journal_transition(const domain::TradingTransition& transition, ActivationReport& report);
    void note_failure(ActivationReport* report, const audit::JournalFailure& failure) noexcept;
    SendResult block(const domain::ExecutionRequest& request, SendRefusal refusal) noexcept;
    std::optional<KillSwitchError> add_working(domain::OrderId client_order_id,
                                               bool in_flight) noexcept;

    audit::JournalWriter* journal_;
    execution::ExecutionPort* port_;
    SecondarySink* sink_;
    const domain::Clock* clock_;
    domain::ProducerId producer_;

    bool active_ = false;
    domain::KillSwitchEpoch epoch_;
    std::optional<domain::Timestamp> activated_at_;
    std::optional<domain::FailClosedCause> cause_;
    std::optional<ActivationSource> source_;

    std::set<std::uint64_t> working_;
    std::set<std::uint64_t> in_flight_;  // Subset of working_.
    std::set<std::uint64_t> cancel_sent_;
};

}  // namespace trading_platform::kill_switch
