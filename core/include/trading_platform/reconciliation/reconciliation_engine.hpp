#pragma once

// Reconciliation engine (TPLAT-033; component-boundaries.md section 1,
// ReconciliationResult; trading-state-machine.md RECONCILING and section 3;
// order-state-machine.md sections 2 and 4, rules U1-U4; rms-invariants.md
// INV-15 and INV-16; kill-switch-and-recovery.md sections 2-3).
//
// ReconciliationEngine compares an internal view (the platform's orders and
// positions) with an external view (the venue's, from a read-only query; in
// PAPER the simulated matcher) and produces a domain::ReconciliationResult:
// MATCH exactly when no discrepancy is found. The free functions map an
// outcome to the trading state machine input, derive the order state machine
// inputs that settle unresolved orders from the external records, count
// unresolved orders for RMS (INV-15), and encode and hash a result.
//
// Rules, each failing closed:
//
//   - Time comes only from the injected domain::Clock, read once per
//     reconcile(). A reading earlier than one already seen is
//     CLOCK_REGRESSION, which latches: every later call returns
//     ENGINE_FAILED. IDENTITY_EXHAUSTED and RESOURCE_EXHAUSTED latch the same
//     way. Errors never consume a contract ID or sequence number.
//   - No external view (the venue cannot be reached) is EXTERNAL_UNAVAILABLE.
//   - A view is VIEW_INVALID unless its source is valid (and the two sources
//     differ), every order has a valid client order ID and instrument, a
//     positive ordered quantity, and 0 <= filled <= ordered, no client order
//     ID appears twice, every position snapshot has the view's position
//     source (INTERNAL or EXTERNAL) and a distinct instrument, and every
//     external order is in an externally observable state
//     (domain::is_resolution_target). A view or snapshot whose as_of is after
//     the clock reading is VIEW_FROM_FUTURE; one older than the policy's
//     max_view_age is VIEW_STALE.
//   - Orders, compared by client order ID in ascending order. An internal
//     order still before the send (INTENT_RECEIVED, RMS_REJECTED,
//     RISK_APPROVED) is not expected externally.
//       ORDER_MISSING_EXTERNALLY  a sent internal order the venue does not
//                                 report (internal = ordered, external = 0).
//       ORDER_MISSING_INTERNALLY  a venue order the platform does not know,
//                                 such as a manual order (internal = 0,
//                                 external = ordered).
//       ORDER_STATE_MISMATCH      both know it, but the instrument, side, or
//                                 ordered quantity differ (quantities are the
//                                 ordered ones; nothing else is compared); or
//                                 the internal order was never sent; or the
//                                 internal state is not a settled state equal
//                                 to the external one (quantities are the
//                                 filled ones). SUBMISSION_PENDING,
//                                 SUBMITTED_UNKNOWN, CANCEL_REQUESTED,
//                                 CANCEL_PENDING, and RECONCILIATION_REQUIRED
//                                 are never settled: MATCH requires every
//                                 in-flight action to have settled (U4 (a)).
//       FILL_MISMATCH             both know it with the same terms, and the
//                                 filled quantities differ. Reported before
//                                 a state mismatch of the same order.
//   - Positions, compared by instrument in ascending order after the orders;
//     an instrument missing from one view has a net position of 0 there.
//       POSITION_MISMATCH         the net positions differ.
//   - The result's header takes the next contract ID and sequence number of
//     the engine's identity and the clock reading; its as_of is the clock
//     reading; its sources are the two views' sources.
//
// No file or network I/O, no ambient time, no randomness, and no execution
// request is issued or received here. Not thread-safe.

#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/order_state_machine.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::reconciliation {

// ---------------------------------------------------------------------------
// Inputs
// ---------------------------------------------------------------------------

// One order as one source sees it.
struct OrderRecord {
    domain::OrderId client_order_id;
    domain::InstrumentId instrument;
    domain::Side side;
    domain::Quantity ordered;
    domain::OrderState state;
    domain::Quantity filled;

    friend bool operator==(const OrderRecord&, const OrderRecord&) = default;
};

// Everything one source reports, as of one time. A flat instrument may be
// left out of `positions`.
struct StateView {
    domain::ProducerId source;
    domain::Timestamp as_of;
    std::vector<OrderRecord> orders;
    std::vector<domain::PositionSnapshot> positions;
};

struct ReconciliationPolicy {
    // Oldest acceptable as_of of a view or snapshot, relative to the clock
    // reading. Must not be negative.
    domain::Duration max_view_age;
};

// IDs for the results the engine produces. All must be valid (non-zero).
struct EngineIdentity {
    domain::ProducerId producer;
    domain::ContractId first_contract_id;
    domain::SequenceNumber first_sequence;
};

// ---------------------------------------------------------------------------
// Outcome
// ---------------------------------------------------------------------------

// Why no result was produced. Numeric values may be journaled or reported;
// never change or reuse them.
enum class ReconciliationError : std::uint8_t {
    EXTERNAL_UNAVAILABLE = 0,  // No external view: the venue cannot be reached.
    VIEW_INVALID = 1,          // A view breaks a rule above.
    VIEW_FROM_FUTURE = 2,      // An as_of is after the clock reading.
    VIEW_STALE = 3,            // An as_of is older than max_view_age.
    CLOCK_REGRESSION = 4,      // A reading earlier than one already seen (latches).
    ENGINE_FAILED = 5,         // An earlier error latched; every call now fails.
    IDENTITY_EXHAUSTED = 6,    // Contract ID or sequence would overflow (latches).
    RESOURCE_EXHAUSTED = 7,    // Allocation failed (latches).
};

inline constexpr std::uint8_t reconciliation_error_count = 8;

constexpr std::string_view to_string(ReconciliationError v) noexcept
{
    switch (v) {
    case ReconciliationError::EXTERNAL_UNAVAILABLE:
        return "EXTERNAL_UNAVAILABLE";
    case ReconciliationError::VIEW_INVALID:
        return "VIEW_INVALID";
    case ReconciliationError::VIEW_FROM_FUTURE:
        return "VIEW_FROM_FUTURE";
    case ReconciliationError::VIEW_STALE:
        return "VIEW_STALE";
    case ReconciliationError::CLOCK_REGRESSION:
        return "CLOCK_REGRESSION";
    case ReconciliationError::ENGINE_FAILED:
        return "ENGINE_FAILED";
    case ReconciliationError::IDENTITY_EXHAUSTED:
        return "IDENTITY_EXHAUSTED";
    case ReconciliationError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    }
    return "INVALID";
}

// The result of one reconcile() call, or why there is none. Reading the
// result of a failed outcome (or the error of a successful one) is a
// programming error and aborts in every build mode.
class ReconciliationOutcome {
  public:
    ReconciliationOutcome(domain::ReconciliationResult result) : state_{std::move(result)} {}
    ReconciliationOutcome(ReconciliationError error) : state_{error} {}

    bool has_value() const noexcept
    {
        return std::holds_alternative<domain::ReconciliationResult>(state_);
    }

    const domain::ReconciliationResult& result() const
    {
        const auto* r = std::get_if<domain::ReconciliationResult>(&state_);
        if (r == nullptr) {
            std::abort();
        }
        return *r;
    }

    ReconciliationError error() const
    {
        const ReconciliationError* e = std::get_if<ReconciliationError>(&state_);
        if (e == nullptr) {
            std::abort();
        }
        return *e;
    }

  private:
    std::variant<domain::ReconciliationResult, ReconciliationError> state_;
};

// ---------------------------------------------------------------------------
// ReconciliationEngine
// ---------------------------------------------------------------------------

class ReconciliationEngine {
  public:
    // nullopt unless every identity field is valid and max_view_age is not
    // negative. The clock must outlive the engine; it is only read.
    static std::optional<ReconciliationEngine> create(const domain::Clock& clock,
                                                      EngineIdentity identity,
                                                      ReconciliationPolicy policy) noexcept;

    // Compares the views (see the rules above). `external` is nullopt when
    // the venue could not be queried.
    [[nodiscard]] ReconciliationOutcome
    reconcile(const StateView& internal, const std::optional<StateView>& external) noexcept;

    std::uint64_t results_produced() const noexcept { return results_produced_; }
    std::optional<domain::Timestamp> latest_time() const noexcept { return latest_time_; }
    bool failed() const noexcept { return failure_.has_value(); }
    // The error that latched the engine, if any.
    std::optional<ReconciliationError> failure() const noexcept { return failure_; }

  private:
    ReconciliationEngine(const domain::Clock& clock, EngineIdentity identity,
                         ReconciliationPolicy policy) noexcept;

    ReconciliationError latch(ReconciliationError error) noexcept;
    ReconciliationOutcome evaluate(const StateView& internal, const StateView& external,
                                   domain::Timestamp now);

    const domain::Clock* clock_;
    domain::ProducerId producer_;
    ReconciliationPolicy policy_;
    std::optional<std::uint64_t> next_contract_id_;
    std::optional<domain::SequenceNumber> next_sequence_;
    std::uint64_t results_produced_ = 0;
    std::optional<domain::Timestamp> latest_time_;
    std::optional<ReconciliationError> failure_;
};

// ---------------------------------------------------------------------------
// Trading state machine input
// ---------------------------------------------------------------------------

// The trading state machine input for an outcome reached in `state`, applied
// at `at`, or nullopt if none is needed:
//
//   MATCH        RECONCILIATION_MATCH in RECONCILING (the human enable is a
//                separate input); nothing in any other state (a MATCH never
//                enables anything by itself).
//   MISMATCH     FAIL_CLOSED_TRIGGER (RECONCILIATION_MISMATCH) in PAPER and
//                SHADOW; RECONCILIATION_MISMATCH in every other state.
//   error        FAIL_CLOSED_TRIGGER in PAPER and SHADOW, with the cause
//                EXECUTION_DISCONNECT for EXTERNAL_UNAVAILABLE,
//                TIME_UNRELIABLE for CLOCK_REGRESSION, and
//                RECONCILIATION_MISMATCH otherwise; RECONCILIATION_UNAVAILABLE
//                in every other state.
//
// Outside RECONCILING, PAPER, and SHADOW the reconciliation events are not in
// the transition table, so the state machine fails closed on them.
std::optional<domain::TradingInput> trading_input_for(const ReconciliationOutcome& outcome,
                                                      domain::ReachableTradingState state,
                                                      domain::Timestamp at) noexcept;

// ---------------------------------------------------------------------------
// Resolution of unresolved orders
// ---------------------------------------------------------------------------

// SUBMITTED_UNKNOWN or RECONCILIATION_REQUIRED: the states that block new
// submissions until reconciliation (INV-15; order-state-machine.md U1).
constexpr bool is_unresolved(domain::OrderState state) noexcept
{
    return state == domain::OrderState::SUBMITTED_UNKNOWN ||
           state == domain::OrderState::RECONCILIATION_REQUIRED;
}

// The number of unresolved orders, for RiskInputs::unresolved_order_count.
// Saturates at the largest value (still blocking).
std::uint32_t unresolved_order_count(std::span<const OrderRecord> orders) noexcept;

// The order state machine input that settles `internal` from the external
// record of the same order, applied at `at`, or nullopt if there is none. The
// records must have the same client order ID, instrument, side, and ordered
// quantity, and the external one an observable state with
// 0 <= filled <= ordered.
//
//   RECONCILIATION_REQUIRED  RECONCILIATION_RESOLVED to the external state
//                            and filled quantity.
//   SUBMITTED_UNKNOWN        the authoritative query result: external
//                            ACKNOWLEDGED, PARTIALLY_FILLED, FILLED, REJECTED
//                            give QUERY_FOUND_WORKING, _PARTIALLY_FILLED,
//                            _FILLED, _REJECTED with the filled quantity.
//                            CANCELLED and EXPIRED have no query event.
//   any other state          nothing.
//
// An order the venue does not report is never resolved here: it stays
// unresolved and blocking, and a human classifies it.
std::optional<domain::OrderInput> resolution_input(const OrderRecord& internal,
                                                   const OrderRecord& external,
                                                   domain::Timestamp at) noexcept;

struct OrderResolution {
    domain::OrderId client_order_id;
    domain::OrderInput input;

    friend bool operator==(const OrderResolution&, const OrderResolution&) = default;
};

// resolution_input() for every internal order with exactly one external
// record of the same client order ID, in the internal view's order. An ID
// that appears more than once in either view is skipped. May throw
// std::bad_alloc.
std::vector<OrderResolution> plan_resolutions(const StateView& internal, const StateView& external,
                                              domain::Timestamp at);

// ---------------------------------------------------------------------------
// Canonical encoding and digest
// ---------------------------------------------------------------------------

inline constexpr std::uint8_t reconciliation_result_encoding_version = 1;

// Canonical bytes of one result, all integers little-endian: version (u8),
// contract ID (u64), producer (u64), sequence (u64), produced_at (i64),
// status (u8), internal source (u64), external source (u64), as_of (i64),
// discrepancy count (u32), then per discrepancy: instrument (u64), kind (u8),
// internal quantity (i64), external quantity (i64). nullopt if there are more
// than 2^32 - 1 discrepancies. May throw std::bad_alloc.
std::optional<std::vector<std::uint8_t>>
encode_reconciliation_result(const domain::ReconciliationResult& result);

// SHA-256 of the canonical bytes, or nullopt if they cannot be encoded or
// hashed. May throw std::bad_alloc.
std::optional<domain::Sha256Digest>
reconciliation_result_digest(const domain::ReconciliationResult& result);

}  // namespace trading_platform::reconciliation
