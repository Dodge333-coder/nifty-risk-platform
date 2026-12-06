#pragma once

// Order state machine for one order lifecycle (TPLAT-012;
// order-state-machine.md sections 1-3).
//
// OrderStateMachine holds the state of one client order and applies inputs to
// it. Section 2 of order-state-machine.md is the authoritative transition
// table; every row is implemented in evaluate(). Any input that does not match
// a row, or that is inconsistent with the order's quantities, is an invalid
// transition: it is rejected (no fill is applied), reported as
// TransitionOutcome::INVALID with a reason, and the order moves to
// RECONCILIATION_REQUIRED. There is no other failure path.
//
// Every apply() returns an OrderTransition record. Journaling it
// (ORDER_STATE_TRANSITION or INVALID_TRANSITION), raising alerts, and
// evaluating the kill-switch policy are the caller's job (TPLAT-014, TPLAT-020,
// TPLAT-040). This header does no I/O and never reads time: every input
// carries the time at which it is applied, taken from an injected Clock.
//
// Nothing here is thread-safe; each instance is used from one thread.

#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace trading_platform::domain {

// ---------------------------------------------------------------------------
// Inputs
// ---------------------------------------------------------------------------

// The events of order-state-machine.md section 2. Numeric values are explicit
// and must never be changed or reused, because transitions are journaled.
enum class OrderTransitionEvent : std::uint8_t {
    RMS_REJECT = 0,
    RMS_APPROVE = 1,
    SEND_ACCEPTED = 2,     // Adapter accepts the request for send.
    APPROVAL_EXPIRED = 3,  // Approval expired before send.
    ACK = 4,
    VENUE_REJECT = 5,
    SEND_OUTCOME_UNKNOWN = 6,  // Timeout, disconnect, or send error for this send.
    PARTIAL_FILL = 7,
    FULL_FILL = 8,  // The fill that completes the ordered quantity.
    QUERY_FOUND_WORKING = 9,
    QUERY_FOUND_PARTIALLY_FILLED = 10,
    QUERY_FOUND_FILLED = 11,
    QUERY_FOUND_REJECTED = 12,
    QUERY_NOT_FOUND = 13,  // Not found after the policy window.
    QUERY_UNAVAILABLE = 14,
    CANCEL_CONFIRMED = 15,  // Solicited, or unsolicited from ACKNOWLEDGED.
    EXPIRY = 16,
    CANCEL_APPROVED = 17,
    CANCEL_SENT = 18,
    CANCEL_REJECTED_FILLED = 19,  // Cancel rejected because the order is already filled.
    CANCEL_TIMEOUT = 20,
    DISCONNECT = 21,
    RESTART = 22,
    RECONCILIATION_RESOLVED = 23,
    SEND_BLOCKED = 24,  // The kill-switch send gate refused the request (TPLAT-052).
};

inline constexpr std::array<OrderTransitionEvent, 25> all_order_transition_events{
    OrderTransitionEvent::RMS_REJECT,
    OrderTransitionEvent::RMS_APPROVE,
    OrderTransitionEvent::SEND_ACCEPTED,
    OrderTransitionEvent::APPROVAL_EXPIRED,
    OrderTransitionEvent::ACK,
    OrderTransitionEvent::VENUE_REJECT,
    OrderTransitionEvent::SEND_OUTCOME_UNKNOWN,
    OrderTransitionEvent::PARTIAL_FILL,
    OrderTransitionEvent::FULL_FILL,
    OrderTransitionEvent::QUERY_FOUND_WORKING,
    OrderTransitionEvent::QUERY_FOUND_PARTIALLY_FILLED,
    OrderTransitionEvent::QUERY_FOUND_FILLED,
    OrderTransitionEvent::QUERY_FOUND_REJECTED,
    OrderTransitionEvent::QUERY_NOT_FOUND,
    OrderTransitionEvent::QUERY_UNAVAILABLE,
    OrderTransitionEvent::CANCEL_CONFIRMED,
    OrderTransitionEvent::EXPIRY,
    OrderTransitionEvent::CANCEL_APPROVED,
    OrderTransitionEvent::CANCEL_SENT,
    OrderTransitionEvent::CANCEL_REJECTED_FILLED,
    OrderTransitionEvent::CANCEL_TIMEOUT,
    OrderTransitionEvent::DISCONNECT,
    OrderTransitionEvent::RESTART,
    OrderTransitionEvent::RECONCILIATION_RESOLVED,
    OrderTransitionEvent::SEND_BLOCKED,
};

constexpr std::string_view to_string(OrderTransitionEvent v) noexcept
{
    switch (v) {
    case OrderTransitionEvent::RMS_REJECT:
        return "RMS_REJECT";
    case OrderTransitionEvent::RMS_APPROVE:
        return "RMS_APPROVE";
    case OrderTransitionEvent::SEND_ACCEPTED:
        return "SEND_ACCEPTED";
    case OrderTransitionEvent::APPROVAL_EXPIRED:
        return "APPROVAL_EXPIRED";
    case OrderTransitionEvent::ACK:
        return "ACK";
    case OrderTransitionEvent::VENUE_REJECT:
        return "VENUE_REJECT";
    case OrderTransitionEvent::SEND_OUTCOME_UNKNOWN:
        return "SEND_OUTCOME_UNKNOWN";
    case OrderTransitionEvent::PARTIAL_FILL:
        return "PARTIAL_FILL";
    case OrderTransitionEvent::FULL_FILL:
        return "FULL_FILL";
    case OrderTransitionEvent::QUERY_FOUND_WORKING:
        return "QUERY_FOUND_WORKING";
    case OrderTransitionEvent::QUERY_FOUND_PARTIALLY_FILLED:
        return "QUERY_FOUND_PARTIALLY_FILLED";
    case OrderTransitionEvent::QUERY_FOUND_FILLED:
        return "QUERY_FOUND_FILLED";
    case OrderTransitionEvent::QUERY_FOUND_REJECTED:
        return "QUERY_FOUND_REJECTED";
    case OrderTransitionEvent::QUERY_NOT_FOUND:
        return "QUERY_NOT_FOUND";
    case OrderTransitionEvent::QUERY_UNAVAILABLE:
        return "QUERY_UNAVAILABLE";
    case OrderTransitionEvent::CANCEL_CONFIRMED:
        return "CANCEL_CONFIRMED";
    case OrderTransitionEvent::EXPIRY:
        return "EXPIRY";
    case OrderTransitionEvent::CANCEL_APPROVED:
        return "CANCEL_APPROVED";
    case OrderTransitionEvent::CANCEL_SENT:
        return "CANCEL_SENT";
    case OrderTransitionEvent::CANCEL_REJECTED_FILLED:
        return "CANCEL_REJECTED_FILLED";
    case OrderTransitionEvent::CANCEL_TIMEOUT:
        return "CANCEL_TIMEOUT";
    case OrderTransitionEvent::DISCONNECT:
        return "DISCONNECT";
    case OrderTransitionEvent::RESTART:
        return "RESTART";
    case OrderTransitionEvent::RECONCILIATION_RESOLVED:
        return "RECONCILIATION_RESOLVED";
    case OrderTransitionEvent::SEND_BLOCKED:
        return "SEND_BLOCKED";
    }
    return "INVALID";
}

// One input to the state machine. Which optional fields are present depends on
// the event; any other combination is malformed (an invalid transition):
//
//   PARTIAL_FILL, FULL_FILL      fill_quantity: this event's fill, positive
//   QUERY_FOUND_*                reported_filled: cumulative filled quantity
//                                reported by the authoritative source
//   RECONCILIATION_RESOLVED      reported_filled and resolved_state
//   every other event            none
//
// `at` is the time the input is applied, from an injected Clock. The state
// machine records it but does not judge time ordering (TPLAT-011 monitor).
struct OrderInput {
    OrderTransitionEvent event;
    Timestamp at;
    std::optional<Quantity> fill_quantity;
    std::optional<Quantity> reported_filled;
    std::optional<OrderState> resolved_state;

    static constexpr OrderInput signal(OrderTransitionEvent event, Timestamp at) noexcept
    {
        return OrderInput{event, at, std::nullopt, std::nullopt, std::nullopt};
    }

    static constexpr OrderInput fill(OrderTransitionEvent event, Quantity quantity,
                                     Timestamp at) noexcept
    {
        return OrderInput{event, at, quantity, std::nullopt, std::nullopt};
    }

    static constexpr OrderInput query_result(OrderTransitionEvent event, Quantity reported_filled,
                                             Timestamp at) noexcept
    {
        return OrderInput{event, at, std::nullopt, reported_filled, std::nullopt};
    }

    static constexpr OrderInput resolution(OrderState resolved_state, Quantity reported_filled,
                                           Timestamp at) noexcept
    {
        return OrderInput{OrderTransitionEvent::RECONCILIATION_RESOLVED, at, std::nullopt,
                          reported_filled, resolved_state};
    }

    friend constexpr bool operator==(const OrderInput&, const OrderInput&) = default;
};

// ---------------------------------------------------------------------------
// Transition results
// ---------------------------------------------------------------------------

enum class TransitionOutcome : std::uint8_t {
    APPLIED = 0,            // A row of the transition table.
    LATE_FILL_ANOMALY = 1,  // Fill on CANCELLED/EXPIRED/REJECTED: applied, then reconcile.
    INVALID = 2,            // Rejected; nothing applied; order to RECONCILIATION_REQUIRED.
};

constexpr std::string_view to_string(TransitionOutcome v) noexcept
{
    switch (v) {
    case TransitionOutcome::APPLIED:
        return "APPLIED";
    case TransitionOutcome::LATE_FILL_ANOMALY:
        return "LATE_FILL_ANOMALY";
    case TransitionOutcome::INVALID:
        return "INVALID";
    }
    return "INVALID_OUTCOME";
}

// Why an input was rejected. Numeric values are journaled; never reuse them.
enum class InvalidTransitionReason : std::uint8_t {
    NOT_IN_TABLE = 0,                // No row for this (state, event).
    MALFORMED_INPUT = 1,             // Optional fields do not match the event.
    OVERFILL = 2,                    // Filled quantity would exceed the ordered quantity.
    FILL_TYPE_MISMATCH = 3,          // Partial fill that completes, or full fill that does not.
    FILLED_QUANTITY_DECREASED = 4,   // Reported cumulative fill below the recorded one.
    REPORTED_QUANTITY_MISMATCH = 5,  // Reported cumulative fill contradicts the reported state.
    INVALID_RESOLUTION_TARGET = 6,   // Reconciliation to a state it may not resolve to.
    CONTRADICTS_CANCEL_REJECT = 7,   // Cancel confirmed after "rejected, already filled".
};

constexpr std::string_view to_string(InvalidTransitionReason v) noexcept
{
    switch (v) {
    case InvalidTransitionReason::NOT_IN_TABLE:
        return "NOT_IN_TABLE";
    case InvalidTransitionReason::MALFORMED_INPUT:
        return "MALFORMED_INPUT";
    case InvalidTransitionReason::OVERFILL:
        return "OVERFILL";
    case InvalidTransitionReason::FILL_TYPE_MISMATCH:
        return "FILL_TYPE_MISMATCH";
    case InvalidTransitionReason::FILLED_QUANTITY_DECREASED:
        return "FILLED_QUANTITY_DECREASED";
    case InvalidTransitionReason::REPORTED_QUANTITY_MISMATCH:
        return "REPORTED_QUANTITY_MISMATCH";
    case InvalidTransitionReason::INVALID_RESOLUTION_TARGET:
        return "INVALID_RESOLUTION_TARGET";
    case InvalidTransitionReason::CONTRADICTS_CANCEL_REJECT:
        return "CONTRADICTS_CANCEL_REJECT";
    }
    return "INVALID_REASON";
}

// States a reconciliation may resolve an order to: the states an authoritative
// external source can observe. States that could lead to a send (and so to a
// resend after SUBMITTED_UNKNOWN) are excluded.
constexpr bool is_resolution_target(OrderState v) noexcept
{
    switch (v) {
    case OrderState::ACKNOWLEDGED:
    case OrderState::PARTIALLY_FILLED:
    case OrderState::FILLED:
    case OrderState::REJECTED:
    case OrderState::CANCELLED:
    case OrderState::EXPIRED:
        return true;
    case OrderState::INTENT_RECEIVED:
    case OrderState::RMS_REJECTED:
    case OrderState::RISK_APPROVED:
    case OrderState::SUBMISSION_PENDING:
    case OrderState::SUBMITTED_UNKNOWN:
    case OrderState::CANCEL_REQUESTED:
    case OrderState::CANCEL_PENDING:
    case OrderState::RECONCILIATION_REQUIRED:
        return false;
    }
    return false;
}

// Record of one apply() call, for the journal. `cumulative_filled` is the
// value after the call.
struct OrderTransition {
    OrderId client_order_id;
    OrderState from;
    OrderState to;
    OrderInput input;
    TransitionOutcome outcome;
    std::optional<InvalidTransitionReason> invalid_reason;
    Quantity cumulative_filled;

    friend constexpr bool operator==(const OrderTransition&, const OrderTransition&) = default;
};

// ---------------------------------------------------------------------------
// OrderStateMachine
// ---------------------------------------------------------------------------

// Invariant: 0 <= cumulative_filled <= ordered quantity, and cumulative_filled
// never decreases.
//
// The client order ID is fixed at creation; orchestration allocates it when the
// intent is accepted, and the RMS issues the ExecutionRequest with the same ID.
class OrderStateMachine {
  public:
    static Result<OrderStateMachine> create(OrderId client_order_id, OrderTerms terms,
                                            Timestamp created_at)
    {
        if (!client_order_id.is_valid()) {
            return ContractError::INVALID_ORDER_ID;
        }
        return OrderStateMachine{client_order_id, std::move(terms), created_at};
    }

    // Applies one input and returns the transition record. Never fails: an
    // invalid input moves the order to RECONCILIATION_REQUIRED.
    [[nodiscard]] OrderTransition apply(const OrderInput& input)
    {
        const OrderState from = state_;
        const Evaluation result = evaluate(input);
        state_ = result.to;
        cumulative_filled_ = result.cumulative_filled;
        cancel_rejected_as_filled_ = result.cancel_rejected_as_filled;
        last_transition_at_ = input.at;
        last_event_ = input.event;
        return OrderTransition{
            client_order_id_,  from, state_, input, result.outcome, result.reason,
            cumulative_filled_};
    }

    OrderId client_order_id() const noexcept { return client_order_id_; }
    const OrderTerms& terms() const noexcept { return terms_; }
    OrderState state() const noexcept { return state_; }
    Quantity ordered_quantity() const noexcept { return terms_.quantity(); }
    Quantity cumulative_filled() const noexcept { return cumulative_filled_; }
    // Ordered minus filled (section 3). Whether it is still live exposure
    // depends on the state; RMS uses the worst case (TPLAT-020).
    Quantity remaining_quantity() const noexcept
    {
        return Quantity{terms_.quantity().value() - cumulative_filled_.value()};
    }
    // Creation time until the first apply().
    Timestamp last_transition_at() const noexcept { return last_transition_at_; }
    // Empty until the first apply().
    std::optional<OrderTransitionEvent> last_event() const noexcept { return last_event_; }
    // True in CANCEL_PENDING after CANCEL_REJECTED_FILLED, until the fill
    // arrives or an authoritative query finds the order working (TPLAT-080).
    bool cancel_rejected_as_filled() const noexcept { return cancel_rejected_as_filled_; }

    friend bool operator==(const OrderStateMachine&, const OrderStateMachine&) = default;

  private:
    OrderStateMachine(OrderId client_order_id, OrderTerms terms, Timestamp created_at)
        : client_order_id_{client_order_id}, terms_{std::move(terms)},
          last_transition_at_{created_at}
    {
    }

    struct Evaluation {
        OrderState to;
        TransitionOutcome outcome;
        std::optional<InvalidTransitionReason> reason;
        Quantity cumulative_filled;
        bool cancel_rejected_as_filled;
    };

    enum class InputShape : std::uint8_t { SIGNAL, FILL, REPORT, RESOLUTION, UNKNOWN };

    static constexpr InputShape shape_of(OrderTransitionEvent event) noexcept
    {
        using E = OrderTransitionEvent;
        switch (event) {
        case E::PARTIAL_FILL:
        case E::FULL_FILL:
            return InputShape::FILL;
        case E::QUERY_FOUND_WORKING:
        case E::QUERY_FOUND_PARTIALLY_FILLED:
        case E::QUERY_FOUND_FILLED:
        case E::QUERY_FOUND_REJECTED:
            return InputShape::REPORT;
        case E::RECONCILIATION_RESOLVED:
            return InputShape::RESOLUTION;
        case E::RMS_REJECT:
        case E::RMS_APPROVE:
        case E::SEND_ACCEPTED:
        case E::APPROVAL_EXPIRED:
        case E::ACK:
        case E::VENUE_REJECT:
        case E::SEND_OUTCOME_UNKNOWN:
        case E::QUERY_NOT_FOUND:
        case E::QUERY_UNAVAILABLE:
        case E::CANCEL_CONFIRMED:
        case E::EXPIRY:
        case E::CANCEL_APPROVED:
        case E::CANCEL_SENT:
        case E::CANCEL_REJECTED_FILLED:
        case E::CANCEL_TIMEOUT:
        case E::DISCONNECT:
        case E::RESTART:
        case E::SEND_BLOCKED:
            return InputShape::SIGNAL;
        }
        return InputShape::UNKNOWN;
    }

    static constexpr bool is_well_formed(const OrderInput& in) noexcept
    {
        const bool fill = in.fill_quantity.has_value();
        const bool reported = in.reported_filled.has_value();
        const bool resolved = in.resolved_state.has_value();
        switch (shape_of(in.event)) {
        case InputShape::SIGNAL:
            return !fill && !reported && !resolved;
        case InputShape::FILL:
            return fill && in.fill_quantity->is_positive() && !reported && !resolved;
        case InputShape::REPORT:
            return !fill && reported && !in.reported_filled->is_negative() && !resolved;
        case InputShape::RESOLUTION:
            return !fill && reported && !in.reported_filled->is_negative() && resolved;
        case InputShape::UNKNOWN:
            return false;
        }
        return false;
    }

    Evaluation applied(OrderState to) const noexcept
    {
        return Evaluation{to, TransitionOutcome::APPLIED, std::nullopt, cumulative_filled_, false};
    }

    Evaluation applied(OrderState to, Quantity filled,
                       bool cancel_rejected_as_filled) const noexcept
    {
        return Evaluation{to, TransitionOutcome::APPLIED, std::nullopt, filled,
                          cancel_rejected_as_filled};
    }

    Evaluation invalid(InvalidTransitionReason reason) const noexcept
    {
        return Evaluation{OrderState::RECONCILIATION_REQUIRED, TransitionOutcome::INVALID, reason,
                          cumulative_filled_, false};
    }

    // Applies a fill of this event's quantity. A fill that completes the order
    // must be FULL_FILL and goes to `full_to`; any other fill must be
    // PARTIAL_FILL and goes to `partial_to`.
    Evaluation apply_fill(const OrderInput& in, OrderState partial_to, OrderState full_to,
                          TransitionOutcome outcome) const noexcept
    {
        const auto next = cumulative_filled_.checked_add(*in.fill_quantity);
        if (!next || *next > ordered_quantity()) {
            return invalid(InvalidTransitionReason::OVERFILL);
        }
        const bool completes = *next == ordered_quantity();
        if (completes != (in.event == OrderTransitionEvent::FULL_FILL)) {
            return invalid(InvalidTransitionReason::FILL_TYPE_MISMATCH);
        }
        const OrderState to = completes ? full_to : partial_to;
        // Only a race fill in CANCEL_PENDING stays there; it keeps the flag as is.
        const bool flag = to == OrderState::CANCEL_PENDING && cancel_rejected_as_filled_;
        return Evaluation{to, outcome, std::nullopt, *next, flag};
    }

    // Moves to `target` with the cumulative filled quantity reported by an
    // authoritative source (query result or reconciliation).
    Evaluation apply_report(OrderState target, Quantity reported) const noexcept
    {
        const Quantity ordered = ordered_quantity();
        if (reported > ordered) {
            return invalid(InvalidTransitionReason::OVERFILL);
        }
        if (reported < cumulative_filled_) {
            return invalid(InvalidTransitionReason::FILLED_QUANTITY_DECREASED);
        }
        bool fits = false;
        switch (target) {
        case OrderState::ACKNOWLEDGED:
        case OrderState::REJECTED:
            fits = reported.is_zero();
            break;
        case OrderState::PARTIALLY_FILLED:
            fits = reported.is_positive() && reported < ordered;
            break;
        case OrderState::FILLED:
            fits = reported == ordered;
            break;
        case OrderState::CANCELLED:
        case OrderState::EXPIRED:
            fits = reported < ordered;
            break;
        case OrderState::INTENT_RECEIVED:
        case OrderState::RMS_REJECTED:
        case OrderState::RISK_APPROVED:
        case OrderState::SUBMISSION_PENDING:
        case OrderState::SUBMITTED_UNKNOWN:
        case OrderState::CANCEL_REQUESTED:
        case OrderState::CANCEL_PENDING:
        case OrderState::RECONCILIATION_REQUIRED:
            return invalid(InvalidTransitionReason::INVALID_RESOLUTION_TARGET);
        }
        if (!fits) {
            return invalid(InvalidTransitionReason::REPORTED_QUANTITY_MISMATCH);
        }
        return applied(target, reported, false);
    }

    Evaluation evaluate(const OrderInput& in) const noexcept
    {
        using E = OrderTransitionEvent;
        using S = OrderState;

        if (!is_well_formed(in)) {
            return invalid(InvalidTransitionReason::MALFORMED_INPUT);
        }
        const E e = in.event;

        // Any non-terminal state: disconnect or restart.
        if (e == E::DISCONNECT || e == E::RESTART) {
            if (is_terminal(state_)) {
                return invalid(InvalidTransitionReason::NOT_IN_TABLE);
            }
            return applied(S::RECONCILIATION_REQUIRED);
        }

        switch (state_) {
        case S::INTENT_RECEIVED:
            if (e == E::RMS_REJECT) {
                return applied(S::RMS_REJECTED);
            }
            if (e == E::RMS_APPROVE) {
                return applied(S::RISK_APPROVED);
            }
            break;

        case S::RISK_APPROVED:
            if (e == E::SEND_ACCEPTED) {
                return applied(S::SUBMISSION_PENDING);
            }
            if (e == E::APPROVAL_EXPIRED) {
                return applied(S::RMS_REJECTED);
            }
            if (e == E::SEND_BLOCKED) {  // Never sent; never re-sent (ADR-0003 D10).
                return applied(S::RMS_REJECTED);
            }
            break;

        case S::SUBMISSION_PENDING:
            if (e == E::ACK) {
                return applied(S::ACKNOWLEDGED);
            }
            if (e == E::VENUE_REJECT) {
                return applied(S::REJECTED);
            }
            if (e == E::SEND_OUTCOME_UNKNOWN) {
                return applied(S::SUBMITTED_UNKNOWN);
            }
            if (e == E::PARTIAL_FILL || e == E::FULL_FILL) {  // Fill before ack.
                return apply_fill(in, S::PARTIALLY_FILLED, S::FILLED, TransitionOutcome::APPLIED);
            }
            break;

        case S::SUBMITTED_UNKNOWN:
            // No path back to SUBMISSION_PENDING: never an automatic resend.
            if (e == E::QUERY_FOUND_WORKING) {
                return apply_report(S::ACKNOWLEDGED, *in.reported_filled);
            }
            if (e == E::QUERY_FOUND_PARTIALLY_FILLED) {
                return apply_report(S::PARTIALLY_FILLED, *in.reported_filled);
            }
            if (e == E::QUERY_FOUND_FILLED) {
                return apply_report(S::FILLED, *in.reported_filled);
            }
            if (e == E::QUERY_FOUND_REJECTED) {
                return apply_report(S::REJECTED, *in.reported_filled);
            }
            if (e == E::QUERY_NOT_FOUND || e == E::QUERY_UNAVAILABLE) {
                return applied(S::RECONCILIATION_REQUIRED);
            }
            break;

        case S::ACKNOWLEDGED:
            if (e == E::PARTIAL_FILL || e == E::FULL_FILL) {
                return apply_fill(in, S::PARTIALLY_FILLED, S::FILLED, TransitionOutcome::APPLIED);
            }
            if (e == E::CANCEL_CONFIRMED) {  // Unsolicited cancel.
                return applied(S::CANCELLED);
            }
            if (e == E::EXPIRY) {
                return applied(S::EXPIRED);
            }
            if (e == E::CANCEL_APPROVED) {
                return applied(S::CANCEL_REQUESTED);
            }
            break;

        case S::PARTIALLY_FILLED:
            if (e == E::PARTIAL_FILL || e == E::FULL_FILL) {
                return apply_fill(in, S::PARTIALLY_FILLED, S::FILLED, TransitionOutcome::APPLIED);
            }
            if (e == E::EXPIRY) {  // Expiry of the remainder.
                return applied(S::EXPIRED);
            }
            if (e == E::CANCEL_APPROVED) {
                return applied(S::CANCEL_REQUESTED);
            }
            break;

        case S::CANCEL_REQUESTED:
            if (e == E::CANCEL_SENT) {
                return applied(S::CANCEL_PENDING);
            }
            break;

        case S::CANCEL_PENDING:
            if (e == E::CANCEL_CONFIRMED) {
                if (cancel_rejected_as_filled_) {
                    return invalid(InvalidTransitionReason::CONTRADICTS_CANCEL_REJECT);
                }
                return applied(S::CANCELLED);
            }
            if (e == E::PARTIAL_FILL || e == E::FULL_FILL) {  // Cancel/fill race.
                return apply_fill(in, S::CANCEL_PENDING, S::FILLED, TransitionOutcome::APPLIED);
            }
            if (e == E::CANCEL_REJECTED_FILLED) {
                // FILLED only after the fill is confirmed: stay here, still
                // counting the remainder as live, until the final fill arrives
                // (or the cancel timeout sends the order to reconciliation).
                return applied(S::CANCEL_PENDING, cumulative_filled_, true);
            }
            if (cancel_rejected_as_filled_ &&
                (e == E::QUERY_FOUND_WORKING || e == E::QUERY_FOUND_PARTIALLY_FILLED)) {
                // The cancel was rejected, but the authoritative query finds
                // the order still working: it was not filled (TPLAT-080;
                // finding F3). Back to working, only with exactly the filled
                // quantity already applied: a fill not yet seen here fails
                // closed instead of being taken from the answer.
                if (*in.reported_filled > cumulative_filled_) {
                    return invalid(InvalidTransitionReason::REPORTED_QUANTITY_MISMATCH);
                }
                return apply_report(e == E::QUERY_FOUND_WORKING ? S::ACKNOWLEDGED
                                                                : S::PARTIALLY_FILLED,
                                    *in.reported_filled);
            }
            if (e == E::CANCEL_TIMEOUT) {
                return applied(S::RECONCILIATION_REQUIRED);
            }
            break;

        case S::RECONCILIATION_REQUIRED:
            if (e == E::RECONCILIATION_RESOLVED) {
                if (!is_resolution_target(*in.resolved_state)) {
                    return invalid(InvalidTransitionReason::INVALID_RESOLUTION_TARGET);
                }
                return apply_report(*in.resolved_state, *in.reported_filled);
            }
            break;

        case S::CANCELLED:
        case S::EXPIRED:
        case S::REJECTED:
            if (e == E::PARTIAL_FILL || e == E::FULL_FILL) {  // Late fill: anomaly.
                return apply_fill(in, S::RECONCILIATION_REQUIRED, S::RECONCILIATION_REQUIRED,
                                  TransitionOutcome::LATE_FILL_ANOMALY);
            }
            break;

        case S::RMS_REJECTED:
        case S::FILLED:
            break;
        }
        return invalid(InvalidTransitionReason::NOT_IN_TABLE);
    }

    OrderId client_order_id_;
    OrderTerms terms_;
    OrderState state_ = OrderState::INTENT_RECEIVED;
    Quantity cumulative_filled_{0};
    Timestamp last_transition_at_;
    std::optional<OrderTransitionEvent> last_event_;
    bool cancel_rejected_as_filled_ = false;
};

}  // namespace trading_platform::domain
