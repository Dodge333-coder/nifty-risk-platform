#pragma once

// Execution port (TPLAT-023; component-boundaries.md section 2, execution-api;
// section 3, rules R3 and R4).
//
// The only interface through which orders leave the platform. It accepts a
// domain::ExecutionRequest (the only thing an adapter accepts, rule R3) and a
// cancel request for a client order ID, and it returns the venue's responses
// as domain::OrderEvent values. Concrete adapters (the simulated matcher for
// PAPER and REPLAY, the test-only synthetic XTS v2 sandbox of TPLAT-054, a
// future broker adapter) implement it; nothing except tests and that sandbox
// depends on a concrete adapter; orchestration sees only the port
// (scripts/check_dependency_direction.py).
//
// Events are never pushed. submit() and request_cancel() only record the
// action; the responses are returned by advance_to(now), in order, and only
// when the caller asks for them. This keeps every adapter step explicit and
// replayable.
//
// Every call fails closed: an error means nothing was accepted and no event
// was returned. Header only; no I/O and no clock reads.

#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::execution {

// Why an execution call failed. Numeric values are reported and may be
// journaled; never change or reuse them. Values SCRIPT_MISSING to
// FILL_PRICE_INVALID are raised only by simulated adapters, whose venue
// responses are scripted.
enum class ExecutionError : std::uint8_t {
    REQUEST_EXPIRED = 0,            // now is not before the request's expiry.
    DUPLICATE_CLIENT_ORDER_ID = 1,  // The client order ID was already submitted.
    UNKNOWN_ORDER = 2,              // Cancel for a client order ID never accepted.
    DUPLICATE_CANCEL = 3,           // A cancel was already requested for the order.
    CLOCK_REGRESSION = 4,           // A time earlier than one already seen (latches).
    ADAPTER_FAILED = 5,             // An earlier error latched; every call now fails.
    RESOURCE_EXHAUSTED = 6,         // Allocation failed (latches).
    IDENTITY_EXHAUSTED = 7,         // Event ID or sequence would overflow (latches).
    TIME_OVERFLOW = 8,              // A scheduled event time does not fit in a Timestamp.
    SCRIPT_MISSING = 9,             // No scripted venue response for the order.
    SCRIPT_DUPLICATE = 10,          // The order already has a script.
    SCRIPT_MALFORMED = 11,          // Event kind, fields, or delays not allowed.
    CANCEL_NOT_SCRIPTED = 12,       // The script has no response to a cancel.
    FILL_EXCEEDS_QUANTITY = 13,     // Cumulative fills would exceed the ordered quantity.
    FILL_TYPE_MISMATCH = 14,        // Partial fill that completes, or full fill that does not.
    FILL_PRICE_INVALID = 15,        // Fill price not positive, or outside the limit price.
    VENUE_UNREACHABLE = 16,         // The venue connection is down (does not latch).
};

inline constexpr std::uint8_t execution_error_count = 17;

constexpr std::string_view to_string(ExecutionError v) noexcept
{
    switch (v) {
    case ExecutionError::REQUEST_EXPIRED:
        return "REQUEST_EXPIRED";
    case ExecutionError::DUPLICATE_CLIENT_ORDER_ID:
        return "DUPLICATE_CLIENT_ORDER_ID";
    case ExecutionError::UNKNOWN_ORDER:
        return "UNKNOWN_ORDER";
    case ExecutionError::DUPLICATE_CANCEL:
        return "DUPLICATE_CANCEL";
    case ExecutionError::CLOCK_REGRESSION:
        return "CLOCK_REGRESSION";
    case ExecutionError::ADAPTER_FAILED:
        return "ADAPTER_FAILED";
    case ExecutionError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    case ExecutionError::IDENTITY_EXHAUSTED:
        return "IDENTITY_EXHAUSTED";
    case ExecutionError::TIME_OVERFLOW:
        return "TIME_OVERFLOW";
    case ExecutionError::SCRIPT_MISSING:
        return "SCRIPT_MISSING";
    case ExecutionError::SCRIPT_DUPLICATE:
        return "SCRIPT_DUPLICATE";
    case ExecutionError::SCRIPT_MALFORMED:
        return "SCRIPT_MALFORMED";
    case ExecutionError::CANCEL_NOT_SCRIPTED:
        return "CANCEL_NOT_SCRIPTED";
    case ExecutionError::FILL_EXCEEDS_QUANTITY:
        return "FILL_EXCEEDS_QUANTITY";
    case ExecutionError::FILL_TYPE_MISMATCH:
        return "FILL_TYPE_MISMATCH";
    case ExecutionError::FILL_PRICE_INVALID:
        return "FILL_PRICE_INVALID";
    case ExecutionError::VENUE_UNREACHABLE:
        return "VENUE_UNREACHABLE";
    }
    return "INVALID";
}

// The events returned by one advance_to() call, or why it failed. Reading the
// events of a failed result (or the error of a successful one) is a
// programming error and aborts in every build mode.
class EventBatch {
  public:
    EventBatch(std::vector<domain::OrderEvent> events) : state_{std::move(events)} {}
    EventBatch(ExecutionError error) : state_{error} {}

    bool has_value() const noexcept
    {
        return std::holds_alternative<std::vector<domain::OrderEvent>>(state_);
    }

    const std::vector<domain::OrderEvent>& events() const
    {
        const auto* v = std::get_if<std::vector<domain::OrderEvent>>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    ExecutionError error() const
    {
        const ExecutionError* e = std::get_if<ExecutionError>(&state_);
        if (e == nullptr) {
            std::abort();
        }
        return *e;
    }

  private:
    std::variant<std::vector<domain::OrderEvent>, ExecutionError> state_;
};

// Port implemented by every execution adapter. Not thread-safe.
class ExecutionPort {
  public:
    virtual ~ExecutionPort() = default;

    // Accepts an approved request for send (order-state-machine.md: RISK_APPROVED
    // to SUBMISSION_PENDING). Returns nullopt when accepted. A request whose
    // expiry is not after the adapter's current time is refused
    // (REQUEST_EXPIRED); the caller then applies APPROVAL_EXPIRED. No event
    // is returned here.
    [[nodiscard]] virtual std::optional<ExecutionError>
    submit(const domain::ExecutionRequest& request) noexcept = 0;

    // Nothing but a domain::ExecutionRequest can be submitted (rule R3;
    // TPLAT-030). Any other argument type, including one that converts to a
    // request, selects this overload and fails to compile. The constraint
    // keeps every value category of ExecutionRequest on the overload above.
    template <typename T>
        requires(!std::is_same_v<std::remove_cvref_t<T>, domain::ExecutionRequest>)
    void submit(T&&) = delete;

    // Sends a cancel for an accepted order. Returns nullopt when sent. The
    // venue's answer (CANCEL_CONFIRMED or CANCEL_REJECTED) and any racing
    // fills arrive from advance_to().
    [[nodiscard]] virtual std::optional<ExecutionError>
    request_cancel(domain::OrderId client_order_id) noexcept = 0;

    // Returns every event due at or before `now`, in delivery order. `now`
    // must not be earlier than any time the adapter has already seen.
    [[nodiscard]] virtual EventBatch advance_to(domain::Timestamp now) noexcept = 0;

  protected:
    // Copy and move only through a concrete type (no slicing through the port).
    ExecutionPort() = default;
    ExecutionPort(const ExecutionPort&) = default;
    ExecutionPort(ExecutionPort&&) = default;
    ExecutionPort& operator=(const ExecutionPort&) = default;
    ExecutionPort& operator=(ExecutionPort&&) = default;
};

}  // namespace trading_platform::execution
