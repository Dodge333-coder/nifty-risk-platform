#pragma once

// Simulated matcher for PAPER and REPLAY (TPLAT-023; system-context.md
// section 3; trading-state-machine.md REPLAY and PAPER; component-boundaries.md
// sections 2-4; order-state-machine.md sections 2-3).
//
// SimulatedMatcher implements the execution port with scripted venue
// responses: the caller scripts, per client order ID, the events the "venue"
// sends after the order is accepted and after a cancel is sent. It is an
// adapter (adapter_sim_matcher): only orchestration and tests may depend on it
// (scripts/check_dependency_direction.py).
//
// Rules, each failing closed (an error means nothing was accepted and no
// event was returned):
//
//   - Time comes only from the injected domain::Clock (submit, request_cancel,
//     step) or from the caller (advance_to). Every reading must be at or after
//     the latest one seen; an earlier one is CLOCK_REGRESSION, which latches:
//     every later call returns ADAPTER_FAILED and no further event is ever
//     returned. RESOURCE_EXHAUSTED and IDENTITY_EXHAUSTED latch the same way.
//   - submit() refuses a request unless the clock reading is before the
//     request's expiry (REQUEST_EXPIRED), its client order ID is new
//     (DUPLICATE_CLIENT_ORDER_ID), and a script for it exists (SCRIPT_MISSING)
//     whose fills fit the request's terms: cumulative fills never exceed the
//     ordered quantity (FILL_EXCEEDS_QUANTITY), a partial fill leaves some
//     quantity open and a full fill completes it exactly (FILL_TYPE_MISMATCH),
//     and every fill price is positive and, for a LIMIT order, no worse than
//     the limit (buy at or below, sell at or above; FILL_PRICE_INVALID). Fill
//     arithmetic is checked. A refused submit changes nothing except the
//     latest time seen.
//   - Scripted events are delivered only by advance_to(now) or step(), never
//     by submit() or request_cancel(). An event is due at the action time
//     plus its delay. Delivery order is (event time, action sequence, script
//     index), where the action sequence counts accepted submits and cancels
//     (lagged and redelivered events: see TPLAT-031 below).
//     A new action is never earlier than the latest time seen, so the order
//     does not depend on how finely time is stepped.
//   - The matcher delivers exactly what was scripted. It does not track the
//     order state: a scripted fill after a confirmed cancel, or a cancel
//     reject after the final fill, is delivered as scripted, and judging it
//     is the order state machine's job (such races end in
//     RECONCILIATION_REQUIRED there).
//   - Each returned OrderEvent gets the next event ID and sequence number of
//     the matcher's identity, produced_at equal to its delivery time (its
//     event time unless it is lagged; TPLAT-031), and the
//     external order ID "SIM-<action sequence of the submit>", except that a
//     SEND_UNKNOWN event carries no external order ID.
//   - digest() is SHA-256 over every returned event in delivery order, each
//     encoded by encode_order_event() and preceded by its length (u32,
//     little-endian), exactly as event_sequence_digest() computes it.
//
// Timeout, disconnect, and the venue's own view (TPLAT-033; the TPLAT-031
// scriptability criterion; component-boundaries.md section 4):
//
//   - The matcher keeps the venue's side of every order it accepted: the
//     venue applies each scripted event at its due time whether or not the
//     event reaches the caller. query_venue() returns that view as of the
//     clock reading: every order the venue received and every net position,
//     both in client order ID and instrument order. A received order is
//     ACKNOWLEDGED (working) until an event changes it. A fill adds to the
//     filled quantity; it sets FILLED once the order is complete, otherwise
//     PARTIALLY_FILLED if the order was working (a late fill on a
//     REJECTED, CANCELLED, or EXPIRED order keeps that state). REJECT,
//     CANCEL_CONFIRMED, and EXPIRY set REJECTED, CANCELLED, and EXPIRED;
//     ACK, CANCEL_REJECTED, and SEND_UNKNOWN change nothing.
//   - Timeout. OrderScript::fate RESPONSES_LOST: the venue receives the order
//     and applies its on_submit events, but none is delivered (the caller
//     sees silence and applies its own send timeout). REQUEST_LOST: the
//     order never reaches the venue; on_submit must be empty and on_cancel
//     absent. Either way submit() accepts the order as usual.
//   - Disconnect. disconnect() drops the connection at the clock reading and
//     reconnect() restores it. While it is down, submit(), request_cancel(),
//     advance_to(), step(), and query_venue() fail with VENUE_UNREACHABLE
//     (not latched; nothing is accepted or returned) and the venue keeps
//     applying due events. reconnect() discards every undelivered event due
//     at or before its clock reading: those responses are lost, but the
//     venue's view keeps their effect. Later events are delivered as usual.
//   - Lost events are never hashed into digest() and never consume an event
//     ID or sequence number.
//
// Scriptable edge cases (TPLAT-031; order-state-machine.md sections 2-3):
//
//   - Cancel timeout. OrderScript::cancel_fate RESPONSES_LOST: the venue
//     receives the cancel and applies its on_cancel events, but none is
//     delivered (the caller sees silence and applies its own cancel timeout).
//     It requires an on_cancel list. The matcher never decides a timeout.
//   - Adversarial delivery. Only an OrderScript with `adversarial` set may
//     give an event a delivery lag or a redelivery, or list CANCEL_REJECTED
//     in on_submit (a cancel reject the platform did not ask for); any of
//     these in a strict script is SCRIPT_MALFORMED. The venue applies an
//     event at its due time; a lagged event is delivered `delivery_lag`
//     later, so it can arrive after events the venue applied later (a fill
//     arriving after its order's cancel confirmation). Its event_time is the
//     venue time and its produced_at the delivery time. A redelivered event
//     is delivered once more, `redeliver_after` after its first delivery,
//     identical in every field (same event ID and sequence number); the
//     venue applies it once. If the first delivery was lost, so is the
//     redelivery. Fill checks are unchanged in either mode: fills that would
//     overfill the order or carry an invalid price are refused at submit().
//     Delivery order is (delivery time, action sequence, script index,
//     redelivery last); in a strict script the delivery time is the event
//     time.
//   - Order queries. query_order() answers for one client order ID as the
//     venue's record at the clock reading (QueryStatus FOUND with the
//     VenueOrder, or NOT_FOUND if the venue never received it), unless the
//     order's script lists query faults: each call takes the next one
//     (NOT_FOUND, UNAVAILABLE, or STALE: the record as of `age` before the
//     clock reading, NOT_FOUND if the venue had not received the order
//     then); once they are used up, answers are the record again. The
//     answer's as_of is the time the record describes. The venue never
//     reports a record it does not hold, so FOUND always matches
//     query_venue() at that time.
//   - Restart. restart() simulates an adapter restart at the clock reading:
//     every undelivered event, due or not, is discarded and counted as lost,
//     and the connection is up afterwards. The venue keeps its orders and
//     keeps applying their scripted events on schedule (query_venue() and
//     query_order() show them), but no event scheduled before the restart
//     is ever delivered. Later submits and cancels are delivered as usual.
//
// No file or network I/O, no ambient time, no randomness, no threads. Not
// thread-safe.

#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/execution/execution_port.hpp>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::adapters {

// ---------------------------------------------------------------------------
// Scripts
// ---------------------------------------------------------------------------

// One scripted venue response, due `delay` after the action it answers. Fill
// events carry a positive quantity and a price; other events carry neither
// (the domain::OrderEvent rule).
struct ScriptedEvent {
    domain::Duration delay;
    domain::OrderEventType type;
    domain::Quantity fill_quantity;
    std::optional<domain::Price> fill_price;
    // Adversarial scripts only (TPLAT-031): time between the venue applying
    // the event and its delivery (not negative), and the time after the first
    // delivery at which it is delivered again (positive).
    domain::Duration delivery_lag{0};
    std::optional<domain::Duration> redeliver_after;

    static constexpr ScriptedEvent signal(domain::Duration delay,
                                          domain::OrderEventType type) noexcept
    {
        return ScriptedEvent{delay, type, domain::Quantity{0}, std::nullopt};
    }

    static constexpr ScriptedEvent fill(domain::Duration delay, domain::OrderEventType type,
                                        domain::Quantity quantity, domain::Price price) noexcept
    {
        return ScriptedEvent{delay, type, quantity, price};
    }

    // This event delivered `lag` after the venue applies it.
    constexpr ScriptedEvent lagged(domain::Duration lag) const noexcept
    {
        ScriptedEvent e = *this;
        e.delivery_lag = lag;
        return e;
    }

    // This event delivered again `after` its first delivery.
    constexpr ScriptedEvent redelivered(domain::Duration after) const noexcept
    {
        ScriptedEvent e = *this;
        e.redeliver_after = after;
        return e;
    }

    friend constexpr bool operator==(const ScriptedEvent&, const ScriptedEvent&) = default;
};

// What happens to a submitted order on the way to the venue and back
// (TPLAT-033). Numeric values are fixed.
enum class SubmitFate : std::uint8_t {
    DELIVERED = 0,       // The venue receives it; its responses are delivered.
    RESPONSES_LOST = 1,  // The venue receives it; no on_submit response arrives.
    REQUEST_LOST = 2,    // The venue never receives it.
};

// What happens to a cancel on the way to the venue and back (TPLAT-031).
// Numeric values are fixed.
enum class CancelFate : std::uint8_t {
    DELIVERED = 0,       // The venue receives it; its on_cancel responses are delivered.
    RESPONSES_LOST = 1,  // The venue receives it and applies on_cancel; nothing is delivered.
};

// A scripted fault for one query_order() call (TPLAT-031). Numeric values are
// fixed.
enum class QueryFault : std::uint8_t {
    NONE = 0,         // The venue's record at the clock reading.
    NOT_FOUND = 1,    // NOT_FOUND, whatever the venue holds.
    UNAVAILABLE = 2,  // The venue cannot answer.
    STALE = 3,        // The venue's record as of `age` before the clock reading.
};

// `age` is positive for STALE and zero otherwise.
struct ScriptedQuery {
    QueryFault fault;
    domain::Duration age{0};

    static constexpr ScriptedQuery of(QueryFault fault) noexcept
    {
        return ScriptedQuery{fault, domain::Duration{0}};
    }

    static constexpr ScriptedQuery stale(domain::Duration age) noexcept
    {
        return ScriptedQuery{QueryFault::STALE, age};
    }

    friend constexpr bool operator==(const ScriptedQuery&, const ScriptedQuery&) = default;
};

// The venue's responses to one client order. Within each list the delays are
// non-negative and non-decreasing.
//
//   on_submit    ACK, REJECT, PARTIAL_FILL, FULL_FILL, CANCEL_CONFIRMED
//                (unsolicited), EXPIRY, SEND_UNKNOWN, and in an adversarial
//                script CANCEL_REJECTED; timed from the submit. No
//                SEND_UNKNOWN unless the fate is DELIVERED; empty if it is
//                REQUEST_LOST.
//   on_cancel    CANCEL_CONFIRMED, CANCEL_REJECTED; timed from the cancel.
//                Absent: a cancel for the order is refused
//                (CANCEL_NOT_SCRIPTED). Must be absent if the fate is
//                REQUEST_LOST, and present if the cancel fate is
//                RESPONSES_LOST.
//   on_query     Faults for successive query_order() calls (TPLAT-031).
//   adversarial  Allows delivery lags, redeliveries, and CANCEL_REJECTED in
//                on_submit (TPLAT-031).
struct OrderScript {
    std::vector<ScriptedEvent> on_submit;
    std::optional<std::vector<ScriptedEvent>> on_cancel;
    SubmitFate fate = SubmitFate::DELIVERED;
    CancelFate cancel_fate = CancelFate::DELIVERED;
    std::vector<ScriptedQuery> on_query;
    bool adversarial = false;
};

// ---------------------------------------------------------------------------
// The venue's view (TPLAT-033)
// ---------------------------------------------------------------------------

// One order as the venue sees it. `state` is ACKNOWLEDGED, PARTIALLY_FILLED,
// FILLED, REJECTED, CANCELLED, or EXPIRED; 0 <= filled <= ordered.
struct VenueOrder {
    domain::OrderId client_order_id;
    domain::InstrumentId instrument;
    domain::Side side;
    domain::Quantity ordered;
    domain::OrderState state;
    domain::Quantity filled;

    friend bool operator==(const VenueOrder&, const VenueOrder&) = default;
};

// Net position (buys minus sells, filled) in one instrument.
struct VenuePosition {
    domain::InstrumentId instrument;
    domain::Quantity net;

    friend bool operator==(const VenuePosition&, const VenuePosition&) = default;
};

struct VenueView {
    domain::Timestamp as_of;
    std::vector<VenueOrder> orders;        // Client order ID order.
    std::vector<VenuePosition> positions;  // Instrument order; every traded instrument.

    friend bool operator==(const VenueView&, const VenueView&) = default;
};

// Numeric values are fixed (TPLAT-031).
enum class QueryStatus : std::uint8_t {
    FOUND = 0,        // `order` is the venue's record as of `as_of`.
    NOT_FOUND = 1,    // The venue reports no such order.
    UNAVAILABLE = 2,  // The venue could not answer.
};

// One answer of query_order(). `order` is present exactly when the status is
// FOUND.
struct OrderQueryAnswer {
    QueryStatus status;
    domain::Timestamp as_of;
    std::optional<VenueOrder> order;

    friend bool operator==(const OrderQueryAnswer&, const OrderQueryAnswer&) = default;
};

// IDs for the events the matcher produces. All must be valid (non-zero).
struct SimulatedMatcherIdentity {
    domain::ProducerId producer;
    domain::ContractId first_event_id;
    domain::SequenceNumber first_sequence;
};

// ---------------------------------------------------------------------------
// Canonical event encoding and digest
// ---------------------------------------------------------------------------

inline constexpr std::uint8_t order_event_encoding_version = 1;

// Canonical bytes of one event, all integers little-endian: version (u8),
// event ID (u64), producer (u64), sequence (u64), produced_at (i64), client
// order ID (u64), external order ID (u8 presence, then u8 length and the
// bytes), type (u8), fill quantity (i64), fill price (u8 presence, then i64
// units), event time (i64). May throw std::bad_alloc.
std::vector<std::uint8_t> encode_order_event(const domain::OrderEvent& event);

// SHA-256 over the events in order, each encoded and preceded by its length
// (u32, little-endian). nullopt if the input exceeds the SHA-256 limit. May
// throw std::bad_alloc.
std::optional<domain::Sha256Digest>
event_sequence_digest(std::span<const domain::OrderEvent> events);

// ---------------------------------------------------------------------------
// SimulatedMatcher
// ---------------------------------------------------------------------------

class SimulatedMatcher final : public execution::ExecutionPort {
  public:
    // nullopt unless every identity field is valid. The clock must outlive
    // the matcher; it is only read.
    static std::optional<SimulatedMatcher> create(const domain::Clock& clock,
                                                  SimulatedMatcherIdentity identity) noexcept;

    // Registers the venue's responses for one client order ID, before its
    // submit. SCRIPT_MALFORMED if an event kind is not allowed in its list,
    // its fill fields do not match its kind, a delay is negative or smaller
    // than the one before it, a delivery lag or redelivery breaks the rules
    // above, the fates do not fit the lists, or a query fault has the wrong
    // age; SCRIPT_DUPLICATE if the ID already has a script or was already
    // submitted; UNKNOWN_ORDER if the ID is invalid.
    [[nodiscard]] std::optional<execution::ExecutionError>
    script_order(domain::OrderId client_order_id, OrderScript script) noexcept;

    [[nodiscard]] std::optional<execution::ExecutionError>
    submit(const domain::ExecutionRequest& request) noexcept override;

    [[nodiscard]] std::optional<execution::ExecutionError>
    request_cancel(domain::OrderId client_order_id) noexcept override;

    [[nodiscard]] execution::EventBatch advance_to(domain::Timestamp now) noexcept override;

    // advance_to(clock.now()).
    [[nodiscard]] execution::EventBatch step() noexcept;

    // Drops the venue connection at the clock reading. SCRIPT_MALFORMED if it
    // is already down.
    [[nodiscard]] std::optional<execution::ExecutionError> disconnect() noexcept;

    // Restores the connection at the clock reading and discards every
    // undelivered event due at or before it. SCRIPT_MALFORMED if it is up.
    [[nodiscard]] std::optional<execution::ExecutionError> reconnect() noexcept;

    // The venue's view as of the clock reading (see the rules above).
    [[nodiscard]] std::variant<VenueView, execution::ExecutionError> query_venue() noexcept;

    // The venue's answer for one client order ID at the clock reading (see
    // the rules above). UNKNOWN_ORDER if the ID is invalid; TIME_OVERFLOW if
    // a STALE age reaches before the earliest Timestamp. While the
    // connection is down, VENUE_UNREACHABLE. An error uses up no query fault.
    [[nodiscard]] std::variant<OrderQueryAnswer, execution::ExecutionError>
    query_order(domain::OrderId client_order_id) noexcept;

    // Simulates an adapter restart at the clock reading (see the rules
    // above). Allowed whether the connection is up or down.
    [[nodiscard]] std::optional<execution::ExecutionError> restart() noexcept;

    bool connected() const noexcept { return connected_; }
    // Events discarded so far: by reconnect() and restart(), and
    // redeliveries of events whose first delivery was lost.
    std::uint64_t events_lost() const noexcept { return events_lost_; }

    // Digest of every event returned so far (see the rules above).
    std::optional<domain::Sha256Digest> digest() const noexcept;

    std::uint64_t events_returned() const noexcept { return events_returned_; }
    std::size_t events_pending() const noexcept { return pending_.size(); }
    std::optional<domain::Timestamp> latest_time() const noexcept { return latest_time_; }
    bool failed() const noexcept { return failure_.has_value(); }
    // The error that latched the matcher, if any.
    std::optional<execution::ExecutionError> failure() const noexcept { return failure_; }

  private:
    // `copy` is 0 for a first delivery and 1 for a redelivery (TPLAT-031).
    struct PendingKey {
        domain::Timestamp time;
        std::uint64_t action;
        std::uint32_t index;
        std::uint8_t copy;

        friend constexpr auto operator<=>(const PendingKey&, const PendingKey&) = default;
    };

    // `venue_time` is the event time; the key's time is the delivery time.
    struct PendingEvent {
        domain::OrderId client_order_id;
        std::optional<domain::ExternalOrderId> external_order_id;
        ScriptedEvent scripted;
        domain::Timestamp venue_time;
    };

    struct AcceptedOrder {
        std::optional<domain::ExternalOrderId> external_order_id;
        std::optional<std::vector<ScriptedEvent>> on_cancel;
        bool cancel_requested = false;
        // The venue's record: the order's terms, and whether it arrived.
        domain::InstrumentId instrument;
        domain::Side side;
        domain::Quantity ordered;
        bool received = true;
        // When it arrived (the submit time), and the cancel fate (TPLAT-031).
        domain::Timestamp received_at;
        CancelFate cancel_fate = CancelFate::DELIVERED;
    };

    // Every scheduled event, delivered or not, for the venue's view; keyed by
    // venue time.
    struct VenueEvent {
        domain::OrderId client_order_id;
        ScriptedEvent scripted;
    };

    // The venue's state of one received order.
    struct Book {
        domain::OrderState state;
        domain::Quantity filled;
    };

    // Query faults of one client order ID and how many were used (TPLAT-031).
    struct QueryFaults {
        std::vector<ScriptedQuery> faults;
        std::size_t used = 0;
    };

    SimulatedMatcher(const domain::Clock& clock, SimulatedMatcherIdentity identity) noexcept;

    execution::ExecutionError latch(execution::ExecutionError error) noexcept;
    // Checks a time against the latest one seen and records it.
    std::optional<execution::ExecutionError> observe(domain::Timestamp now) noexcept;
    // Schedules `events` from `at` under action sequence `action`: delivery
    // entries (first deliveries unless `deliver` is false, and redeliveries)
    // into `pending`, venue entries into `venue`. May throw std::bad_alloc.
    std::optional<execution::ExecutionError>
    schedule(domain::Timestamp at, std::uint64_t action, domain::OrderId client_order_id,
             const std::optional<domain::ExternalOrderId>& external_order_id,
             const std::vector<ScriptedEvent>& events, bool deliver,
             std::map<PendingKey, PendingEvent>& pending,
             std::map<PendingKey, VenueEvent>& venue) const;
    // The venue's book as of `as_of`: every order received at or before it,
    // with the venue events due at or before it applied. nullopt if the log
    // is inconsistent (unreachable). May throw std::bad_alloc.
    std::optional<std::map<std::uint64_t, Book>> venue_book(domain::Timestamp as_of) const;

    const domain::Clock* clock_;
    domain::ProducerId producer_;
    std::optional<std::uint64_t> next_event_id_;
    std::optional<domain::SequenceNumber> next_sequence_;
    std::optional<std::uint64_t> next_action_;

    std::map<std::uint64_t, OrderScript> scripts_;
    std::map<std::uint64_t, AcceptedOrder> orders_;
    std::map<PendingKey, PendingEvent> pending_;
    std::map<PendingKey, VenueEvent> venue_log_;
    std::map<std::uint64_t, QueryFaults> queries_;
    // First deliveries awaiting their redelivery, by (action, index).
    std::map<std::pair<std::uint64_t, std::uint32_t>, domain::OrderEvent> redeliveries_;

    audit::Sha256 hasher_;
    std::uint64_t events_returned_ = 0;
    std::uint64_t events_lost_ = 0;
    bool connected_ = true;
    std::optional<domain::Timestamp> latest_time_;
    std::optional<execution::ExecutionError> failure_;
};

}  // namespace trading_platform::adapters
