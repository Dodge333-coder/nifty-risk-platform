#pragma once

// Production orchestration engine (TPLAT-053; ADR-0003 D1-D8;
// order-state-machine.md sections 2-4; kill-switch-and-recovery.md).
//
// OrchestrationEngine owns the order state machines of the orders it sends.
// It is the production event-handling path between the RMS (its caller), the
// kill-switch send gate, the execution port, and the journal:
//
//   - send_request() takes an ExecutionRequest the caller obtained from the
//     RMS (orchestration has no rms dependency, ADR-0003 D1), creates the
//     order state machine (INTENT_RECEIVED, then RMS_APPROVE), and sends the
//     request through KillSwitchController::send(), the only production send
//     path (TPLAT-052). SENT applies SEND_ACCEPTED, BLOCKED applies
//     SEND_BLOCKED, and a REQUEST_EXPIRED refusal applies APPROVAL_EXPIRED.
//     A request is never sent twice.
//   - poll() reads the clock once, takes the port's due events, and applies
//     each on arrival (no reordering buffer, ADR-0003 D7). Every received
//     event is journaled as ORDER_EVENT before de-duplication (ADR-0003 D4).
//     A fill whose venue fill identifier was already seen for the order with
//     the same event type, quantity, and price is not applied and is
//     journaled as DUPLICATE_SUPPRESSED (ADR-0003 D2). A fill that reuses a
//     seen identifier with any other terms (CONFLICT, ADR-0003 Addendum 2), a
//     fill without an identifier, or one that would exceed the configured
//     per-order identifier capacity (ADR-0003 D3), is never applied: the
//     state machine receives the fill event without its quantity, which it
//     rejects as MALFORMED_INPUT, so the order moves to
//     RECONCILIATION_REQUIRED with nothing applied. An event for an order the
//     engine does not hold is journaled and fails closed (ORDER_STATE_UNKNOWN).
//   - poll() then applies the configured timeouts (ADR-0003 D5): no venue
//     event within send_ack_window after the send gives SEND_OUTCOME_UNKNOWN;
//     an order still in CANCEL_PENDING cancel_ack_window after its cancel was
//     sent gives CANCEL_TIMEOUT, unless the venue rejected the cancel (see
//     "Rejected cancel" below); an approved request not sent by its expiry
//     gives APPROVAL_EXPIRED. Timeout never implies "not sent" and nothing is
//     ever re-sent.
//   - poll() then queries every order in SUBMITTED_UNKNOWN through the
//     OrderQueryPort (ADR-0003 D6). An answer moves an order only along the
//     QUERY_* rows of order-state-machine.md section 2: FOUND working,
//     partially filled, filled, or rejected; NOT_FOUND once not_found_window
//     has passed since the send; and QUERY_UNAVAILABLE once
//     max_query_attempts answers were unavailable, stale (older than
//     query_answer_max_age, or later than the clock), or not mappable to a
//     row (for example FOUND cancelled). Attempts are query_retry_backoff
//     apart. A reported quantity that contradicts local state is rejected by
//     the state machine, which moves the order to RECONCILIATION_REQUIRED.
//
// Fail closed (order-state-machine.md section 4.1, U1 and U5). While the
// trading state is PAPER or SHADOW, an invalid or late-fill transition
// raises INVALID_ORDER_TRANSITION, and an order entering SUBMITTED_UNKNOWN
// or RECONCILIATION_REQUIRED raises ORDER_STATE_UNKNOWN: the machine goes to
// HALTED, so the RMS rejects every new intent until reconciliation MATCH and
// a human enable (U4). Outside PAPER and SHADOW nothing can be sent, and
// nothing is raised (the start-up states would go to DISABLED). A journal
// failure raises JOURNAL_WRITE_FAILURE, a clock reading earlier than the
// previous one raises TIME_UNRELIABLE, and an allocation failure raises
// ORDER_STATE_UNKNOWN; each latches the engine unavailable: send_request()
// then refuses every request.
//
// Every cause the engine raises goes through
// KillSwitchController::activate_on_trigger (TPLAT-068 ruling, option (a)):
// the kill switch sets its latch, moves to a new epoch, applies
// FAIL_CLOSED_TRIGGER at its own clock reading, journals the activation, the
// TRADING_STATE_TRANSITION, and the cancel summary, and cancels the working
// orders. The cancels are the kill-switch policy of U3, not the block. So
// every halt, whoever raised it, needs the same two-step recovery: a latch
// reset by an operator, then OPERATOR_RECOVERY, reconciliation MATCH, and a
// human enable. The engine applies the cancel summary of its own activation
// to its orders when the public call that raised it returns (never inside an
// order loop), and keeps the report for take_activation().
//
// Kill switch. The engine registers nothing itself: send() registers a sent
// order as working and in flight. The engine reports order_acknowledged()
// when the venue shows the order (ACK, a fill, or a FOUND answer) and
// order_terminal() when it is terminal, and registers an order resolved to a
// working state by reconciliation. After an activation raised by the caller,
// the caller passes the CancelSummary to apply_cancel_summary(): acknowledged
// orders take CANCEL_APPROVED and CANCEL_SENT, in-flight orders take
// SEND_OUTCOME_UNKNOWN and are then queried (ADR-0003 D11).
//
// Restart (ADR-0003 D3). rebuild_from_journal() rebuilds every order state
// machine and the de-duplication memory from the journal: it re-applies each
// journaled transition and requires the identical record, and it re-runs
// the de-duplication decision for each journaled ORDER_EVENT and requires
// exactly the journaled DUPLICATE_SUPPRESSED records, in order. Any
// difference fails closed. restore() then builds an engine from the result
// and applies RESTART to every non-terminal order.
//
// Circuit breaker (TPLAT-079; ADR-0004 E6, finding F2). An engine created
// with an ExecutionCircuitBreaker reports every adapter fault it sees to it:
// a port call refused with an adapter fault (is_adapter_fault), an
// UNAVAILABLE query answer, a NOT_FOUND answer applied once not_found_window
// has passed, a disconnect, and an adapter restart. It also reports every
// sign of a healthy venue, which clears the consecutive count: a request or
// cancel the port took, a non-empty event batch, and a FOUND answer applied.
// When a fault trips the breaker, the engine raises EXECUTION_DISCONNECT
// through the kill switch, like every engine halt. While the breaker is
// open, send_request() refuses every request with CIRCUIT_OPEN before the
// order is created, so nothing reaches the gate, even after the latch is
// reset and trading is enabled again. Only an operator closes the breaker
// (ExecutionCircuitBreaker::reset), and never before its minimum open
// duration has passed. Nothing is ever probed or re-sent.
//
// Rejected cancel (TPLAT-080; ADR-0004 E6, finding F3, Q08). Every
// CANCEL_REJECTED is applied as CANCEL_REJECTED_FILLED: the order waits in
// CANCEL_PENDING for its fill, which is applied through the de-duplication
// as usual and moves it to FILLED. Whether the venue rejects a cancel only
// for a filled order is unconfirmed (Q08), so once cancel_ack_window has
// passed without the fill, the engine asks the OrderQueryPort before timing
// out, with the SUBMITTED_UNKNOWN attempts and backoff. An answer at or
// after the cancel was sent that finds the order working (ACKNOWLEDGED or
// PARTIALLY_FILLED, with exactly the quantity already applied) moves it back
// to that state: the cancel was rejected, not filled, nothing is halted,
// and the kill switch is told (cancel_rejected) so that
// request_kill_switch_cancels() sends its cancel again. Any other answer is
// unusable; a FILLED answer leaves the fill time to arrive. Once
// max_query_attempts answers were unusable, CANCEL_TIMEOUT is applied, as
// before TPLAT-080 (RECONCILIATION_REQUIRED, fail closed). A working answer
// that contradicts the applied quantity is an invalid transition (fail
// closed). Without a rate limiter the engine never cancels again by itself
// (see "Rate limits" below).
//
// After a disconnect (on_disconnect), every non-terminal order is in
// RECONCILIATION_REQUIRED, and only reconciliation (apply_authoritative)
// settles it. Fills delivered after the reconnect are journaled and their
// identifiers remembered, but not applied to such an order; once
// reconciliation has settled it from the venue's cumulative quantity, a
// redelivery of those fills is suppressed as a duplicate, and an identifier
// reused with other terms is still a CONFLICT (ADR-0003 Addendum 2).
//
// Rate limits (TPLAT-081; ADR-0004 E6, Q03). An engine created with a
// VenueRateLimiter counts, in a sliding window of its clock readings, every
// place and cancel call it makes or applies (the venue's shared order limit;
// R-XTS-I gives 10 per second) and every order query (R-XTS-I gives 1 per
// second for the order book and order history). The limiter never refuses
// a cancel: a cancel reduces exposure, so refusing one would fail open.
// Instead send_request() refuses a new request, before the order is
// created, with RATE_LIMITED when the window has no room left above the
// cancel_headroom kept for cancels, and with CANCEL_BUDGET_EXHAUSTED once
// session_cancel_budget cancels were taken by the venue (an order-to-trade
// guard; the exchange's own threshold is unconfirmed, Q11, Q14). Neither
// halts the engine. A query over the query limit is deferred to a later
// poll(): it is not an attempt and not an unusable answer. While the
// kill-switch latch is set and some of its cancels were not taken (for
// example refused by the venue's rate limit, or sent while disconnected),
// poll() calls request_kill_switch_cancels() itself, at most once per
// cancel_retry_backoff after the activation or the previous pass, and not
// while the order window is full. Refusals and passes are counted
// (EngineCounters), not journaled. Every value is synthetic until the
// broker's limits are applied by an approved configuration.
//
// No I/O, no ambient time (the Clock is injected and read once per call), no
// randomness, no threads, no assert. Every member function is noexcept;
// allocation failure is reported, never thrown. Not thread-safe: one instance
// is used from one thread.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/order_state_machine.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/execution/execution_port.hpp>
#include <trading_platform/kill_switch/kill_switch.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::orchestration {

// ---------------------------------------------------------------------------
// Authoritative order query port (ADR-0003 D6)
// ---------------------------------------------------------------------------

// What the venue said about one order. Numeric values may be reported; never
// change or reuse them.
enum class QueryStatus : std::uint8_t {
    FOUND = 0,        // The venue holds the order (venue_state and filled given).
    NOT_FOUND = 1,    // The venue has no record of the order.
    UNAVAILABLE = 2,  // No answer: error, timeout, or disconnected.
};

inline constexpr std::uint8_t query_status_count = 3;

constexpr std::string_view to_string(QueryStatus v) noexcept
{
    switch (v) {
    case QueryStatus::FOUND:
        return "FOUND";
    case QueryStatus::NOT_FOUND:
        return "NOT_FOUND";
    case QueryStatus::UNAVAILABLE:
        return "UNAVAILABLE";
    }
    return "INVALID";
}

// One answer. venue_state is present exactly when the status is FOUND;
// filled is the venue's cumulative filled quantity (zero unless FOUND). as_of
// is the time the answer describes.
struct OrderQueryAnswer {
    QueryStatus status;
    domain::Timestamp as_of;
    std::optional<domain::OrderState> venue_state;
    domain::Quantity filled;

    friend constexpr bool operator==(const OrderQueryAnswer&, const OrderQueryAnswer&) = default;
};

// Asks the venue for the authoritative state of one order. Implemented by an
// execution adapter or a sandbox (TPLAT-054); tests wrap the simulated
// matcher. It must not throw; a failure is an UNAVAILABLE answer. Whether
// Symphony XTS v2 offers such a query, and its semantics, are
// CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION.
class OrderQueryPort {
  public:
    virtual ~OrderQueryPort() = default;

    [[nodiscard]] virtual OrderQueryAnswer
    query_order(domain::OrderId client_order_id) noexcept = 0;

  protected:
    OrderQueryPort() = default;
    OrderQueryPort(const OrderQueryPort&) = default;
    OrderQueryPort(OrderQueryPort&&) = default;
    OrderQueryPort& operator=(const OrderQueryPort&) = default;
    OrderQueryPort& operator=(OrderQueryPort&&) = default;
};

// ---------------------------------------------------------------------------
// Configuration (ADR-0003 D3, D5, D6)
// ---------------------------------------------------------------------------

// Every window, retry count, and capacity of the engine. Nothing here has a
// default: the values depend on venue latency and rate limits (Q03, Q06) and
// are unconfirmed; tests use synthetic values only. The configuration is
// identified by its version and the SHA-256 checksum of its canonical
// encoding (config_checksum()), and the engine runs only a configuration
// whose version and checksum match an approved domain::ConfigRecord.
struct OrchestrationConfig {
    domain::ConfigVersion version;
    domain::Duration send_ack_window;       // Send to first venue event.
    domain::Duration cancel_ack_window;     // Cancel sent to leaving CANCEL_PENDING.
    domain::Duration query_answer_max_age;  // Oldest usable query answer.
    domain::Duration not_found_window;      // Send to a NOT_FOUND that counts.
    domain::Duration query_retry_backoff;   // Between query attempts.
    std::uint32_t max_query_attempts;       // Unusable answers before QUERY_UNAVAILABLE.
    std::uint32_t max_fill_ids_per_order;   // De-duplication memory per order.

    friend bool operator==(const OrchestrationConfig&, const OrchestrationConfig&) = default;
};

// Format version of the canonical encoding that config_checksum() hashes:
//
//   size  field
//   1     encoding version (orchestration_config_format_version)
//   1     version length v (u8)
//   v     version (ASCII)
//   8 x5  the five durations above, in order (i64 ns, little-endian)
//   4 x2  max_query_attempts, max_fill_ids_per_order (u32, little-endian)
inline constexpr std::uint8_t orchestration_config_format_version = 1;

// Why a configuration was refused. Numeric values may be reported; never
// change or reuse them.
enum class ConfigError : std::uint8_t {
    NON_POSITIVE_WINDOW = 0,  // A duration is zero or negative.
    ZERO_ATTEMPTS = 1,        // max_query_attempts is zero.
    ZERO_CAPACITY = 2,        // max_fill_ids_per_order is zero.
    VERSION_MISMATCH = 3,     // The approved record names another version.
    CHECKSUM_MISMATCH = 4,    // The approved checksum is not the config's.
};

inline constexpr std::uint8_t config_error_count = 5;

constexpr std::string_view to_string(ConfigError v) noexcept
{
    switch (v) {
    case ConfigError::NON_POSITIVE_WINDOW:
        return "NON_POSITIVE_WINDOW";
    case ConfigError::ZERO_ATTEMPTS:
        return "ZERO_ATTEMPTS";
    case ConfigError::ZERO_CAPACITY:
        return "ZERO_CAPACITY";
    case ConfigError::VERSION_MISMATCH:
        return "VERSION_MISMATCH";
    case ConfigError::CHECKSUM_MISMATCH:
        return "CHECKSUM_MISMATCH";
    }
    return "INVALID";
}

// SHA-256 of the canonical encoding above. Pure.
domain::Sha256Digest config_checksum(const OrchestrationConfig& config) noexcept;

// nullopt if the values are usable and `approved` names this version and
// checksum; otherwise the first problem, in the order of ConfigError.
std::optional<ConfigError> check_config(const OrchestrationConfig& config,
                                        const domain::ConfigRecord& approved) noexcept;

// ---------------------------------------------------------------------------
// Fill de-duplication (ADR-0003 D2, D3)
// ---------------------------------------------------------------------------

// The de-duplication decision for one received event. Numeric values may be
// reported; never change or reuse them.
enum class FillDisposition : std::uint8_t {
    NOT_A_FILL = 0,          // Not a fill: no decision needed.
    APPLY = 1,               // A fill with an identifier not seen before (now remembered).
    DUPLICATE = 2,           // Seen for this order with the same terms: suppressed.
    MISSING_ID = 3,          // A fill without an identifier: never applied.
    CAPACITY_EXCEEDED = 4,   // A new identifier, but the order's memory is full.
    RESOURCE_EXHAUSTED = 5,  // Allocation failed: never applied.
    CONFLICT = 6,            // Seen for this order with other terms: never applied.
};

inline constexpr std::uint8_t fill_disposition_count = 7;

constexpr std::string_view to_string(FillDisposition v) noexcept
{
    switch (v) {
    case FillDisposition::NOT_A_FILL:
        return "NOT_A_FILL";
    case FillDisposition::APPLY:
        return "APPLY";
    case FillDisposition::DUPLICATE:
        return "DUPLICATE";
    case FillDisposition::MISSING_ID:
        return "MISSING_ID";
    case FillDisposition::CAPACITY_EXCEEDED:
        return "CAPACITY_EXCEEDED";
    case FillDisposition::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    case FillDisposition::CONFLICT:
        return "CONFLICT";
    }
    return "INVALID";
}

// The venue fill identifiers seen per order, at most `capacity` per order,
// each with the terms of the fill that first carried it (event type,
// quantity, price). A later fill with a seen identifier is a DUPLICATE only
// if all three terms are equal; otherwise it is a CONFLICT (ADR-0003
// Addendum 2, finding F1): a venue that reuses an identifier for a second
// execution is never read as a redelivery when the terms differ. Two
// executions with the same identifier and identical terms cannot be told
// apart from a redelivery here; reconciliation remains the check for them.
// The single decision function used live and when rebuilding from the
// journal, so both reach the same decisions. Identifiers are never forgotten
// while the engine runs (see the TPLAT-053 handoff, section 10).
class FillDeduplicator {
  public:
    // nullopt if capacity is zero.
    static std::optional<FillDeduplicator> create(std::uint32_t capacity) noexcept;

    // Decides for one event of a held order and remembers a new identifier.
    FillDisposition admit(const domain::OrderEvent& event) noexcept;

    std::uint32_t capacity() const noexcept { return capacity_; }
    std::size_t seen_count(domain::OrderId client_order_id) const noexcept;
    bool has_seen(domain::OrderId client_order_id, const domain::VenueFillId& id) const noexcept;

    friend bool operator==(const FillDeduplicator&, const FillDeduplicator&) = default;

  private:
    explicit FillDeduplicator(std::uint32_t capacity) noexcept : capacity_{capacity} {}

    // A seen identifier and the terms of the fill that first carried it.
    struct SeenFill {
        domain::VenueFillId id;
        domain::OrderEventType type;
        domain::Quantity quantity;
        std::optional<domain::Price> price;

        friend bool operator==(const SeenFill&, const SeenFill&) = default;
    };

    std::uint32_t capacity_;
    std::map<std::uint64_t, std::vector<SeenFill>> seen_;
};

// ---------------------------------------------------------------------------
// Rebuild from the journal (ADR-0003 D3, D4)
// ---------------------------------------------------------------------------

// Why a rebuild failed. Numeric values may be reported; never change or
// reuse them.
enum class RebuildError : std::uint8_t {
    MALFORMED_RECORD = 0,      // A record of a used type does not decode.
    MISSING_TERMS = 1,         // No approved RISK_DECISION gives the order's terms.
    CONFLICTING_TERMS = 2,     // Two approved decisions name the same client order ID.
    TRANSITION_MISMATCH = 3,   // Re-applying a journaled input gives another record.
    SUPPRESSION_MISMATCH = 4,  // The de-duplication decisions differ from the journal.
    INVALID_CAPACITY = 5,      // Capacity zero.
    RESOURCE_EXHAUSTED = 6,
};

inline constexpr std::uint8_t rebuild_error_count = 7;

constexpr std::string_view to_string(RebuildError v) noexcept
{
    switch (v) {
    case RebuildError::MALFORMED_RECORD:
        return "MALFORMED_RECORD";
    case RebuildError::MISSING_TERMS:
        return "MISSING_TERMS";
    case RebuildError::CONFLICTING_TERMS:
        return "CONFLICTING_TERMS";
    case RebuildError::TRANSITION_MISMATCH:
        return "TRANSITION_MISMATCH";
    case RebuildError::SUPPRESSION_MISMATCH:
        return "SUPPRESSION_MISMATCH";
    case RebuildError::INVALID_CAPACITY:
        return "INVALID_CAPACITY";
    case RebuildError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    }
    return "INVALID";
}

// The failure and the sequence number of the record concerned (0 if none).
struct RebuildFailure {
    RebuildError error;
    std::uint64_t record_sequence;

    friend constexpr bool operator==(const RebuildFailure&, const RebuildFailure&) = default;
};

// What the journal says the engine held.
struct RebuiltState {
    std::map<std::uint64_t, domain::OrderStateMachine> orders;
    FillDeduplicator deduplicator;
    std::uint64_t order_events;           // ORDER_EVENT records read.
    std::uint64_t suppressed_duplicates;  // DUPLICATE_SUPPRESSED records matched.
    std::uint64_t transitions;            // Transition records re-applied.
};

using RebuildResult = std::variant<RebuiltState, RebuildFailure>;

// Rebuilds from verified journal records (audit::verify_journal or a
// JournalReader), in sequence order. Only ORDER_EVENT, ORDER_STATE_TRANSITION,
// INVALID_TRANSITION, and DUPLICATE_SUPPRESSED records of `producer` are
// read, plus every approved RISK_DECISION (version 2, for the order terms).
// Pure.
RebuildResult rebuild_from_journal(std::span<const audit::JournalRecord> records,
                                   domain::ProducerId producer,
                                   std::uint32_t fill_id_capacity) noexcept;

// ---------------------------------------------------------------------------
// Execution circuit breaker (TPLAT-079; ADR-0004 E6, finding F2)
// ---------------------------------------------------------------------------

// True for a port error that says the adapter or the venue connection is
// unhealthy: VENUE_UNREACHABLE, ADAPTER_FAILED, RESOURCE_EXHAUSTED,
// IDENTITY_EXHAUSTED, CLOCK_REGRESSION, TIME_OVERFLOW, every error of a
// simulated venue's scripts and fill checks, and any undefined value (fail
// closed). False for the four errors about the caller's own request, which
// say nothing about the venue.
constexpr bool is_adapter_fault(execution::ExecutionError e) noexcept
{
    switch (e) {
    case execution::ExecutionError::REQUEST_EXPIRED:
    case execution::ExecutionError::DUPLICATE_CLIENT_ORDER_ID:
    case execution::ExecutionError::UNKNOWN_ORDER:
    case execution::ExecutionError::DUPLICATE_CANCEL:
        return false;
    default:
        return true;
    }
}

// What the breaker counted. Numeric values may be reported; never change or
// reuse them.
enum class BreakerFault : std::uint8_t {
    PORT_ERROR = 0,         // A port call refused with an adapter fault.
    QUERY_UNAVAILABLE = 1,  // The order query gave no answer.
    QUERY_NOT_FOUND = 2,    // NOT_FOUND applied after not_found_window (F2, Q06).
    DISCONNECT = 3,         // The venue connection was lost.
    ADAPTER_RESTART = 4,    // The adapter restarted.
};

inline constexpr std::uint8_t breaker_fault_count = 5;

constexpr std::string_view to_string(BreakerFault v) noexcept
{
    switch (v) {
    case BreakerFault::PORT_ERROR:
        return "PORT_ERROR";
    case BreakerFault::QUERY_UNAVAILABLE:
        return "QUERY_UNAVAILABLE";
    case BreakerFault::QUERY_NOT_FOUND:
        return "QUERY_NOT_FOUND";
    case BreakerFault::DISCONNECT:
        return "DISCONNECT";
    case BreakerFault::ADAPTER_RESTART:
        return "ADAPTER_RESTART";
    }
    return "INVALID";
}

// Numeric values may be reported; never change or reuse them.
enum class BreakerState : std::uint8_t {
    CLOSED = 0,  // Requests may be sent; consecutive faults are counted.
    OPEN = 1,    // Tripped: every request is refused until an operator reset.
};

inline constexpr std::uint8_t breaker_state_count = 2;

constexpr std::string_view to_string(BreakerState v) noexcept
{
    switch (v) {
    case BreakerState::CLOSED:
        return "CLOSED";
    case BreakerState::OPEN:
        return "OPEN";
    }
    return "INVALID";
}

// Why reset() was refused; the breaker then stays OPEN. Numeric values may
// be reported; never change or reuse them.
enum class BreakerError : std::uint8_t {
    NOT_OPEN = 0,          // The breaker is CLOSED.
    COOL_OFF_ACTIVE = 1,   // min_open_duration has not passed since the trip.
    CLOCK_UNRELIABLE = 2,  // The reading is earlier than the trip, or the interval overflows.
};

inline constexpr std::uint8_t breaker_error_count = 3;

constexpr std::string_view to_string(BreakerError v) noexcept
{
    switch (v) {
    case BreakerError::NOT_OPEN:
        return "NOT_OPEN";
    case BreakerError::COOL_OFF_ACTIVE:
        return "COOL_OFF_ACTIVE";
    case BreakerError::CLOCK_UNRELIABLE:
        return "CLOCK_UNRELIABLE";
    }
    return "INVALID";
}

// The threshold the TPLAT-079 Gate 0 names as an example. Like every
// orchestration window it is synthetic: no venue fault rate is confirmed
// (Q03, Q06), and CircuitBreakerConfig has no default.
inline constexpr std::uint32_t example_failure_threshold = 3;

struct CircuitBreakerConfig {
    std::uint32_t failure_threshold;     // Consecutive faults that trip (at least 1).
    domain::Duration min_open_duration;  // Trip to the earliest reset (zero or more).

    friend constexpr bool operator==(const CircuitBreakerConfig&,
                                     const CircuitBreakerConfig&) = default;
};

// The fault that tripped the breaker.
struct BreakerTrip {
    BreakerFault fault;
    std::optional<execution::ExecutionError> error;  // PORT_ERROR: the port's error.
    domain::Timestamp at;                            // The engine's clock reading.
    std::uint32_t consecutive_faults;                // The threshold, when tripped.

    friend constexpr bool operator==(const BreakerTrip&, const BreakerTrip&) = default;
};

// Counts consecutive adapter faults and trips (CLOSED to OPEN) when the
// count reaches failure_threshold. A fault is counted whatever the state;
// a success clears the count only while CLOSED, so it never closes an open
// breaker. There is no automatic or half-open recovery: probing the venue
// would mean sending an order. Only reset(), which needs an
// OperatorAuthority (the kill switch's passkey, created only by the
// operator-control plane), closes it, and only once min_open_duration has
// passed since the trip at the injected clock's reading. The clock is read
// by reset() alone; faults carry the caller's reading. The breaker is not
// persisted: after a restart the trading state machine starts in BOOT and
// needs reconciliation and the human enable anyway.
//
// No I/O, no ambient time, no allocation. Not thread-safe: one instance is
// used from one thread.
class ExecutionCircuitBreaker {
  public:
    // nullopt unless failure_threshold is at least 1 and min_open_duration
    // is not negative. The clock must outlive the breaker.
    static std::optional<ExecutionCircuitBreaker> create(const CircuitBreakerConfig& config,
                                                         const domain::Clock& clock) noexcept;

    // One breaker per engine: no copies.
    ExecutionCircuitBreaker(const ExecutionCircuitBreaker&) = delete;
    ExecutionCircuitBreaker& operator=(const ExecutionCircuitBreaker&) = delete;
    ExecutionCircuitBreaker(ExecutionCircuitBreaker&&) noexcept = default;
    ExecutionCircuitBreaker& operator=(ExecutionCircuitBreaker&&) = delete;
    ~ExecutionCircuitBreaker() = default;

    BreakerState state() const noexcept { return state_; }
    bool allows_send() const noexcept { return state_ == BreakerState::CLOSED; }

    // Counts one fault at `at` (any fault value; an undefined one counts
    // too). True exactly when this fault tripped the breaker.
    bool record_fault(BreakerFault fault, domain::Timestamp at,
                      std::optional<execution::ExecutionError> error = std::nullopt) noexcept;

    // Evidence of a healthy venue: clears the consecutive count while
    // CLOSED; does nothing while OPEN.
    void record_success() noexcept;

    // Closes an open breaker for an operator at the clock reading. Refused
    // with NOT_OPEN, CLOCK_UNRELIABLE, or COOL_OFF_ACTIVE (checked in that
    // order); the breaker is then unchanged. It never changes the kill
    // switch or the trading state: the latch reset and the recovery path
    // are separate operator steps.
    [[nodiscard]] std::optional<BreakerError>
    reset(const kill_switch::OperatorAuthority& authority) noexcept;

    std::uint32_t consecutive_faults() const noexcept { return consecutive_; }
    std::uint64_t faults() const noexcept { return faults_; }  // Every fault counted.
    std::uint64_t trips() const noexcept { return trips_; }
    std::uint64_t resets() const noexcept { return resets_; }
    // The latest trip; kept as evidence after a reset.
    const std::optional<BreakerTrip>& last_trip() const noexcept { return last_trip_; }
    std::optional<domain::OperatorId> last_reset_by() const noexcept { return last_reset_by_; }
    std::optional<domain::Timestamp> last_reset_at() const noexcept { return last_reset_at_; }
    const CircuitBreakerConfig& config() const noexcept { return config_; }

  private:
    ExecutionCircuitBreaker(const CircuitBreakerConfig& config, const domain::Clock& clock) noexcept
        : config_{config}, clock_{&clock}
    {
    }

    CircuitBreakerConfig config_;
    const domain::Clock* clock_;
    BreakerState state_ = BreakerState::CLOSED;
    std::uint32_t consecutive_ = 0;
    std::uint64_t faults_ = 0;
    std::uint64_t trips_ = 0;
    std::uint64_t resets_ = 0;
    std::optional<BreakerTrip> last_trip_;
    std::optional<domain::OperatorId> last_reset_by_;
    std::optional<domain::Timestamp> last_reset_at_;
};

// ---------------------------------------------------------------------------
// Venue rate limiter and cancel budget (TPLAT-081; ADR-0004 E6, Q03)
// ---------------------------------------------------------------------------

// Why send_request() refused a new request. Numeric values may be reported;
// never change or reuse them.
enum class ThrottleReason : std::uint8_t {
    ORDER_RATE = 0,     // The order window has no room above cancel_headroom.
    CANCEL_BUDGET = 1,  // session_cancel_budget cancels were taken by the venue.
};

inline constexpr std::uint8_t throttle_reason_count = 2;

constexpr std::string_view to_string(ThrottleReason v) noexcept
{
    switch (v) {
    case ThrottleReason::ORDER_RATE:
        return "ORDER_RATE";
    case ThrottleReason::CANCEL_BUDGET:
        return "CANCEL_BUDGET";
    }
    return "INVALID";
}

// Nothing here has a default: the venue's limits are documented (Q03,
// R-XTS-I) but whether they apply per account, application, or IP, and the
// exchange's order-to-trade threshold (Q11, Q14), are unconfirmed; tests use
// synthetic values only.
struct RateLimitConfig {
    domain::Duration window;                // The sliding window (positive).
    std::uint32_t max_order_calls;          // Place and cancel calls per window (at least 1).
    std::uint32_t cancel_headroom;          // Of those, kept for cancels (below max_order_calls).
    std::uint32_t max_queries;              // Order queries per window (at least 1).
    std::uint32_t session_cancel_budget;    // Cancels taken before new sends stop (at least 1).
    domain::Duration cancel_retry_backoff;  // Between kill-switch cancel passes (positive).

    friend constexpr bool operator==(const RateLimitConfig&, const RateLimitConfig&) = default;
};

// Counts venue calls in a sliding window: a call recorded at t counts until
// t + window (exclusive). Each window keeps only its newest max calls, which
// is exactly enough to tell whether it is full. A reading earlier than the
// newest call recorded is taken as that call's time (later, so it counts
// longer: fail closed), and a call whose age cannot be computed or is
// negative still counts. Cancels taken by the venue are also counted for the
// session (the engine's lifetime): the budget is never replenished, not
// persisted, and starts again after a restart, like the circuit breaker.
//
// It never refuses a cancel and never reads a clock: every reading comes
// from the caller (the engine's injected clock). No I/O, no ambient time;
// memory is allocated by create() only. Not thread-safe.
class VenueRateLimiter {
  public:
    // nullopt unless window and cancel_retry_backoff are positive,
    // max_order_calls, max_queries, and session_cancel_budget are at least 1,
    // cancel_headroom is below max_order_calls, and memory was available.
    static std::optional<VenueRateLimiter> create(const RateLimitConfig& config) noexcept;

    // One limiter per engine: no copies.
    VenueRateLimiter(const VenueRateLimiter&) = delete;
    VenueRateLimiter& operator=(const VenueRateLimiter&) = delete;
    VenueRateLimiter(VenueRateLimiter&&) noexcept = default;
    VenueRateLimiter& operator=(VenueRateLimiter&&) = delete;
    ~VenueRateLimiter() = default;

    // nullopt if a new request may be sent at `now`: CANCEL_BUDGET first,
    // then ORDER_RATE when the order calls in the window plus
    // cancel_headroom reach max_order_calls.
    std::optional<ThrottleReason> check_send(domain::Timestamp now) const noexcept;
    // True when the order calls in the window reach max_order_calls.
    bool order_window_full(domain::Timestamp now) const noexcept;
    // Place or cancel calls made at `at`, whatever the port answered.
    void record_order_calls(domain::Timestamp at, std::uint32_t calls) noexcept;
    // Cancels the port took (the session budget).
    void record_cancels_taken(std::uint32_t cancels) noexcept;
    // Records one order query at `now` and returns true if the query window
    // has room; otherwise records nothing and returns false.
    [[nodiscard]] bool try_query(domain::Timestamp now) noexcept;

    std::uint32_t order_calls_in_window(domain::Timestamp now) const noexcept;
    std::uint32_t queries_in_window(domain::Timestamp now) const noexcept;
    bool cancel_budget_exhausted() const noexcept
    {
        return cancels_taken_ >= config_.session_cancel_budget;
    }
    std::uint64_t order_calls() const noexcept { return order_calls_; }  // Since creation.
    std::uint64_t queries() const noexcept { return queries_; }  // Admitted, since creation.
    std::uint64_t cancels_taken() const noexcept { return cancels_taken_; }
    const RateLimitConfig& config() const noexcept { return config_; }

  private:
    // The newest `capacity` call times, oldest first (a ring).
    struct Window {
        std::vector<domain::Timestamp> times;  // Allocated once, capacity entries.
        std::size_t next = 0;                  // Where the next call is written.
        std::size_t size = 0;
    };

    VenueRateLimiter(const RateLimitConfig& config, Window orders, Window queries) noexcept
        : config_{config}, orders_{std::move(orders)}, queries_window_{std::move(queries)}
    {
    }

    std::uint32_t in_window(const Window& w, domain::Timestamp now) const noexcept;
    static void record(Window& w, domain::Timestamp at) noexcept;

    RateLimitConfig config_;
    Window orders_;
    Window queries_window_;
    std::uint64_t order_calls_ = 0;
    std::uint64_t queries_ = 0;
    std::uint64_t cancels_taken_ = 0;
};

// ---------------------------------------------------------------------------
// Results
// ---------------------------------------------------------------------------

// What send_request() did. Numeric values may be reported; never change or
// reuse them.
enum class SendRequestStatus : std::uint8_t {
    SENT = 0,                     // SEND_ACCEPTED: the port took the request.
    BLOCKED = 1,                  // SEND_BLOCKED: refused by the kill-switch gate (journaled).
    APPROVAL_EXPIRED = 2,         // APPROVAL_EXPIRED: the port refused it as expired.
    NOT_SENT = 3,                 // Refused by the gate's registration or the port; stays
                                  // RISK_APPROVED until its expiry, never re-sent.
    DUPLICATE_ORDER = 4,          // The client order ID is already held: nothing done.
    ENGINE_UNAVAILABLE = 5,       // The engine is latched unavailable: nothing done.
    CIRCUIT_OPEN = 6,             // The circuit breaker is open: nothing done (TPLAT-079).
    RATE_LIMITED = 7,             // No room in the order window: nothing done (TPLAT-081).
    CANCEL_BUDGET_EXHAUSTED = 8,  // The session's cancel budget is used: nothing done.
};

inline constexpr std::uint8_t send_request_status_count = 9;

constexpr std::string_view to_string(SendRequestStatus v) noexcept
{
    switch (v) {
    case SendRequestStatus::SENT:
        return "SENT";
    case SendRequestStatus::BLOCKED:
        return "BLOCKED";
    case SendRequestStatus::APPROVAL_EXPIRED:
        return "APPROVAL_EXPIRED";
    case SendRequestStatus::NOT_SENT:
        return "NOT_SENT";
    case SendRequestStatus::DUPLICATE_ORDER:
        return "DUPLICATE_ORDER";
    case SendRequestStatus::ENGINE_UNAVAILABLE:
        return "ENGINE_UNAVAILABLE";
    case SendRequestStatus::CIRCUIT_OPEN:
        return "CIRCUIT_OPEN";
    case SendRequestStatus::RATE_LIMITED:
        return "RATE_LIMITED";
    case SendRequestStatus::CANCEL_BUDGET_EXHAUSTED:
        return "CANCEL_BUDGET_EXHAUSTED";
    }
    return "INVALID";
}

// `gate` is the kill switch's answer whenever the request reached it.
struct SendRequestResult {
    SendRequestStatus status;
    std::optional<kill_switch::SendResult> gate;

    friend constexpr bool operator==(const SendRequestResult&, const SendRequestResult&) = default;
};

// Why an order-level call was refused. Numeric values may be reported; never
// change or reuse them.
enum class OrderCallError : std::uint8_t {
    UNKNOWN_ORDER = 0,       // The engine does not hold the order.
    NOT_CANCELLABLE = 1,     // Not ACKNOWLEDGED, PARTIALLY_FILLED, or CANCEL_REQUESTED.
    PORT_REFUSED = 2,        // The port refused the cancel (stays CANCEL_REQUESTED).
    NOT_AUTHORITATIVE = 3,   // Not a QUERY_* or RECONCILIATION_RESOLVED input.
    ENGINE_UNAVAILABLE = 4,  // Latched unavailable, or the clock went backward.
};

inline constexpr std::uint8_t order_call_error_count = 5;

constexpr std::string_view to_string(OrderCallError v) noexcept
{
    switch (v) {
    case OrderCallError::UNKNOWN_ORDER:
        return "UNKNOWN_ORDER";
    case OrderCallError::NOT_CANCELLABLE:
        return "NOT_CANCELLABLE";
    case OrderCallError::PORT_REFUSED:
        return "PORT_REFUSED";
    case OrderCallError::NOT_AUTHORITATIVE:
        return "NOT_AUTHORITATIVE";
    case OrderCallError::ENGINE_UNAVAILABLE:
        return "ENGINE_UNAVAILABLE";
    }
    return "INVALID";
}

// Running totals since the engine was created.
struct EngineCounters {
    std::uint64_t requests_sent = 0;
    std::uint64_t requests_blocked = 0;
    std::uint64_t requests_not_sent = 0;
    std::uint64_t approvals_expired = 0;
    std::uint64_t events_received = 0;
    std::uint64_t events_applied = 0;
    std::uint64_t duplicates_suppressed = 0;
    std::uint64_t fills_without_id = 0;
    std::uint64_t fills_over_capacity = 0;
    std::uint64_t fill_id_conflicts = 0;  // A seen identifier with other terms (CONFLICT).
    std::uint64_t events_for_unknown_orders = 0;
    std::uint64_t malformed_events = 0;  // Undefined event type: not journaled or applied.
    std::uint64_t send_timeouts = 0;
    std::uint64_t cancel_timeouts = 0;
    std::uint64_t queries = 0;
    std::uint64_t query_answers_applied = 0;
    std::uint64_t query_answers_unusable = 0;  // Unavailable, stale, unmappable, early NOT_FOUND.
    std::uint64_t cancels_sent = 0;
    std::uint64_t cancels_refused = 0;
    std::uint64_t transitions = 0;
    std::uint64_t invalid_transitions = 0;
    std::uint64_t late_fill_anomalies = 0;
    std::uint64_t fail_closed_triggers = 0;  // Kill-switch activations raised by the engine.
    std::uint64_t kill_switch_errors = 0;    // Registration calls the kill switch refused.
    std::uint64_t port_errors = 0;           // Failed advance_to() calls.
    std::uint64_t breaker_trips = 0;         // Faults that tripped the circuit breaker.
    std::uint64_t breaker_refusals = 0;      // Requests refused with CIRCUIT_OPEN.
    std::uint64_t cancel_reject_checks = 0;  // Queries started for a rejected cancel (TPLAT-080).
    std::uint64_t cancel_rejects_resolved = 0;  // Rejected cancels found working (TPLAT-080).
    std::uint64_t rate_limited_sends = 0;       // Requests refused with RATE_LIMITED (TPLAT-081).
    std::uint64_t cancel_budget_refusals = 0;   // Requests refused with CANCEL_BUDGET_EXHAUSTED.
    std::uint64_t queries_deferred = 0;         // Due queries held back by the query limit.
    std::uint64_t cancel_retries = 0;           // Kill-switch cancel passes poll() started.
    std::uint64_t cancel_retries_deferred = 0;  // Due passes held back by a full order window.

    friend constexpr bool operator==(const EngineCounters&, const EngineCounters&) = default;
};

// ---------------------------------------------------------------------------
// OrchestrationEngine
// ---------------------------------------------------------------------------

class OrchestrationEngine {
  public:
    // nullopt unless the config passes check_config() and `producer` is
    // valid. Everything referenced must outlive the engine; `port` must be
    // the port the kill switch sends through. `breaker` and `limiter` are
    // optional (the header comment); an engine created without them behaves
    // as before TPLAT-079 and TPLAT-081.
    static std::optional<OrchestrationEngine>
    create(const OrchestrationConfig& config, const domain::ConfigRecord& approved,
           audit::JournalWriter& journal, execution::ExecutionPort& port,
           OrderQueryPort& query_port, kill_switch::KillSwitchController& kill_switch,
           domain::TradingStateMachine& trading, const domain::Clock& clock,
           domain::ProducerId producer, ExecutionCircuitBreaker* breaker = nullptr,
           VenueRateLimiter* limiter = nullptr) noexcept;

    // As create(), holding the rebuilt orders and de-duplication memory, then
    // applies RESTART to every non-terminal order (journaled). The rebuilt
    // capacity must equal the config's. Restored orders have no request and
    // are not registered with the kill switch.
    static std::optional<OrchestrationEngine> restore(
        const OrchestrationConfig& config, const domain::ConfigRecord& approved,
        audit::JournalWriter& journal, execution::ExecutionPort& port, OrderQueryPort& query_port,
        kill_switch::KillSwitchController& kill_switch, domain::TradingStateMachine& trading,
        const domain::Clock& clock, domain::ProducerId producer, RebuiltState rebuilt,
        ExecutionCircuitBreaker* breaker = nullptr, VenueRateLimiter* limiter = nullptr) noexcept;

    OrchestrationEngine(const OrchestrationEngine&) = delete;
    OrchestrationEngine& operator=(const OrchestrationEngine&) = delete;
    OrchestrationEngine(OrchestrationEngine&&) noexcept = default;
    OrchestrationEngine& operator=(OrchestrationEngine&&) = delete;
    ~OrchestrationEngine() = default;

    // Sends an RMS-issued request (see the header comment).
    [[nodiscard]] SendRequestResult send_request(const domain::ExecutionRequest& request) noexcept;

    // Events, timeouts, and queries at one clock reading (header comment).
    // Returns the port's error if advance_to() failed (timeouts and queries
    // still run; VENUE_UNREACHABLE is expected while disconnected).
    std::optional<execution::ExecutionError> poll() noexcept;

    // A cancel approved by the caller: CANCEL_APPROVED (from ACKNOWLEDGED or
    // PARTIALLY_FILLED), then the port's cancel and CANCEL_SENT. An order
    // left in CANCEL_REQUESTED by a refused cancel is retried by calling
    // again.
    [[nodiscard]] std::optional<OrderCallError> request_cancel(domain::OrderId id) noexcept;

    // The cancels of a kill-switch activation raised by the caller, or of
    // request_cancels() (see the header comment).
    void apply_cancel_summary(const kill_switch::CancelSummary& summary) noexcept;

    // KillSwitchController::request_cancels(), then apply_cancel_summary()
    // of its result (TPLAT-080): sends the kill-switch cancels not yet sent,
    // for example after a reconnect, or once a rejected cancel was found
    // working. nullopt, and nothing sent, if the clock went backward.
    std::optional<kill_switch::CancelSummary> request_kill_switch_cancels() noexcept;

    // The report of the engine's latest kill-switch activation, once: the
    // engine has already applied its cancel summary, and the caller only
    // observes it. Empty if there was none since the last call.
    std::optional<kill_switch::ActivationReport> take_activation() noexcept;

    // The connection to the venue was lost, or the adapter restarted: every
    // non-terminal order takes DISCONNECT or RESTART, then the trading state
    // fails closed (EXECUTION_DISCONNECT or ORDER_STATE_UNKNOWN).
    void on_disconnect() noexcept;
    void on_adapter_restart() noexcept;

    // An authoritative input from reconciliation (rc::plan_resolutions): a
    // QUERY_* or RECONCILIATION_RESOLVED input, applied at the clock reading.
    [[nodiscard]] std::optional<OrderCallError>
    apply_authoritative(domain::OrderId id, const domain::OrderInput& input) noexcept;

    // The order's state machine; nullptr if the engine does not hold it.
    const domain::OrderStateMachine* order(domain::OrderId id) const noexcept;
    std::size_t order_count() const noexcept { return orders_.size(); }
    // Orders in SUBMITTED_UNKNOWN or RECONCILIATION_REQUIRED (U1).
    std::uint32_t unresolved_count() const noexcept;
    // Client order IDs of held orders, ascending. Empty if memory ran out.
    std::vector<domain::OrderId> order_ids() const noexcept;

    const FillDeduplicator& deduplicator() const noexcept { return dedup_; }
    const EngineCounters& counters() const noexcept { return counters_; }
    // The causes the engine raised through the kill switch, in order.
    const std::vector<domain::FailClosedCause>& triggers() const noexcept { return triggers_; }
    // The first journal failure, if any (the engine is then unavailable).
    const std::optional<audit::JournalFailure>& journal_failure() const noexcept
    {
        return journal_failure_;
    }
    bool clock_regressed() const noexcept { return clock_regressed_; }
    bool internal_failure() const noexcept { return internal_failure_; }
    bool available() const noexcept
    {
        return !journal_failure_ && !clock_regressed_ && !internal_failure_;
    }
    const OrchestrationConfig& config() const noexcept { return config_; }
    // The breaker the engine reports to; nullptr if it has none.
    const ExecutionCircuitBreaker* circuit_breaker() const noexcept { return breaker_; }
    // The rate limiter the engine counts with; nullptr if it has none.
    const VenueRateLimiter* rate_limiter() const noexcept { return limiter_; }

  private:
    struct TrackedOrder {
        domain::OrderStateMachine machine;
        std::optional<domain::Timestamp> expires_at;  // Approved but not sent.
        std::optional<domain::Timestamp> sent_at;
        std::optional<domain::Timestamp> cancel_sent_at;
        std::optional<domain::Timestamp> query_due;
        std::uint32_t query_attempts = 0;
        bool heard = false;       // A venue event arrived since the send.
        bool registered = false;  // Working order in the kill switch.
        bool in_flight = false;   // Sent, not yet shown by the venue.
    };

    OrchestrationEngine(const OrchestrationConfig& config, audit::JournalWriter& journal,
                        execution::ExecutionPort& port, OrderQueryPort& query_port,
                        kill_switch::KillSwitchController& kill_switch,
                        domain::TradingStateMachine& trading, const domain::Clock& clock,
                        domain::ProducerId producer, FillDeduplicator dedup,
                        ExecutionCircuitBreaker* breaker, VenueRateLimiter* limiter) noexcept;

    // Reads the clock; nullopt (and fails closed once) if it went backward.
    std::optional<domain::Timestamp> read_clock() noexcept;
    void process_event(const domain::OrderEvent& event, domain::Timestamp now) noexcept;
    void apply_timeouts(domain::Timestamp now) noexcept;
    void run_queries(domain::Timestamp now) noexcept;
    void query_one(std::uint64_t id, TrackedOrder& order, domain::Timestamp now) noexcept;
    void connection_event(domain::OrderTransitionEvent event, domain::FailClosedCause cause,
                          std::optional<BreakerFault> fault) noexcept;
    domain::OrderTransition apply(std::uint64_t id, TrackedOrder& order,
                                  const domain::OrderInput& input, domain::Timestamp now) noexcept;
    void update_kill_switch(std::uint64_t id, TrackedOrder& order,
                            const domain::OrderTransition& t) noexcept;
    void fail_closed(domain::FailClosedCause cause, domain::Timestamp now) noexcept;
    // Reports a fault to the breaker, if any (a port error only if it is an
    // adapter fault); a trip raises EXECUTION_DISCONNECT.
    void breaker_fault(BreakerFault fault, domain::Timestamp now,
                       std::optional<execution::ExecutionError> error = std::nullopt) noexcept;
    void breaker_success() noexcept;
    // Counts place or cancel calls with the limiter, if any.
    void count_order_calls(domain::Timestamp now, std::uint32_t calls,
                           std::uint32_t cancels_taken) noexcept;
    // The automatic kill-switch cancel pass of poll() (TPLAT-081).
    void retry_kill_switch_cancels(domain::Timestamp now) noexcept;
    // Applies the cancel summary of the engine's own activation; every
    // public call that can raise one does this on return (Settle).
    class Settle;
    void settle() noexcept;
    void apply_cancels(const kill_switch::CancelSummary& summary, domain::Timestamp now) noexcept;
    void journal(const audit::JournalResult<audit::JournalEntry>& entry,
                 domain::Timestamp now) noexcept;
    void note_journal_failure(const audit::JournalFailure& failure, domain::Timestamp now) noexcept;
    void note_internal_failure(domain::Timestamp now) noexcept;

    OrchestrationConfig config_;
    audit::JournalWriter* journal_;
    execution::ExecutionPort* port_;
    OrderQueryPort* query_port_;
    kill_switch::KillSwitchController* kill_switch_;
    domain::TradingStateMachine* trading_;
    const domain::Clock* clock_;
    domain::ProducerId producer_;
    ExecutionCircuitBreaker* breaker_;
    VenueRateLimiter* limiter_;

    FillDeduplicator dedup_;
    std::map<std::uint64_t, TrackedOrder> orders_;
    EngineCounters counters_;
    std::vector<domain::FailClosedCause> triggers_;
    std::optional<domain::Timestamp> last_reading_;
    std::optional<audit::JournalFailure> journal_failure_;
    std::optional<kill_switch::ActivationReport> activation_;  // Not yet taken.
    std::optional<domain::Timestamp> cancels_due_;       // activation_'s cancels, not yet applied.
    std::optional<domain::Timestamp> last_cancel_pass_;  // Latest kill-switch cancel pass.
    bool clock_regressed_ = false;
    bool internal_failure_ = false;
};

}  // namespace trading_platform::orchestration
