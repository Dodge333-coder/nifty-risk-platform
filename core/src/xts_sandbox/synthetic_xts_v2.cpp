// Synthetic Symphony XTS v2 execution model (TPLAT-054; ADR-0003 D12-D14 and
// Addendum 1). See the header for the rules; every venue behaviour is an
// UNCONFIRMED fixture flag.

#include <trading_platform/adapters/simulated_matcher.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/execution/execution_port.hpp>
#include <trading_platform/orchestration/orchestration.hpp>
#include <trading_platform/sandbox/synthetic_xts_v2.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::sandbox {

namespace d = domain;
namespace ad = adapters;
namespace o = orchestration;
using execution::EventBatch;
using execution::ExecutionError;

namespace {

constexpr bool defined(RateLimitMode v) noexcept
{
    return static_cast<std::uint8_t>(v) < rate_limit_mode_count;
}
constexpr bool defined(FillIdMode v) noexcept
{
    return static_cast<std::uint8_t>(v) < fill_id_mode_count;
}
constexpr bool defined(QueryMode v) noexcept
{
    return static_cast<std::uint8_t>(v) < query_mode_count;
}
constexpr bool defined(CancelMode v) noexcept
{
    return static_cast<std::uint8_t>(v) < cancel_mode_count;
}

constexpr d::Duration zero{0};

// The scripted events with the response latency added to every delay;
// nullopt if a delay overflows. May throw std::bad_alloc.
std::optional<std::vector<ad::ScriptedEvent>> delayed(const std::vector<ad::ScriptedEvent>& events,
                                                      d::Duration latency)
{
    std::vector<ad::ScriptedEvent> out;
    out.reserve(events.size());
    for (const ad::ScriptedEvent& e : events) {
        const auto delay = e.delay.checked_add(latency);
        if (!delay) {
            return std::nullopt;
        }
        ad::ScriptedEvent shifted = e;
        shifted.delay = *delay;
        out.push_back(shifted);
    }
    return out;
}

o::OrderQueryAnswer unavailable(d::Timestamp now) noexcept
{
    return o::OrderQueryAnswer{o::QueryStatus::UNAVAILABLE, now, std::nullopt, d::Quantity{0}};
}

}  // namespace

std::optional<FixtureError> check_fixture(const XtsFixture& fixture) noexcept
{
    if (fixture.response_latency.is_negative()) {
        return FixtureError::NEGATIVE_LATENCY;
    }
    if (!defined(fixture.rate_limit) || !defined(fixture.fill_ids) || !defined(fixture.query) ||
        !defined(fixture.cancel)) {
        return FixtureError::UNDEFINED_MODE;
    }
    const bool limited = fixture.rate_limit != RateLimitMode::NONE;
    const bool limit_fields_ok =
        limited ? fixture.max_actions_per_window > 0u && fixture.rate_window > zero
                : fixture.max_actions_per_window == 0u && fixture.rate_window == zero;
    if (!limit_fields_ok) {
        return FixtureError::RATE_LIMIT_FIELDS;
    }
    const bool lagging = fixture.query == QueryMode::LAGGING;
    const bool lag_ok =
        lagging ? fixture.query_visibility_lag > zero : fixture.query_visibility_lag == zero;
    if (!lag_ok) {
        return FixtureError::VISIBILITY_FIELDS;
    }
    return std::nullopt;
}

std::variant<SyntheticXtsV2, FixtureError>
SyntheticXtsV2::create(const d::Clock& clock, ad::SimulatedMatcherIdentity identity,
                       const XtsFixture& fixture) noexcept
{
    if (const auto problem = check_fixture(fixture)) {
        return *problem;
    }
    auto matcher = ad::SimulatedMatcher::create(clock, identity);
    if (!matcher) {
        return FixtureError::INVALID_IDENTITY;
    }
    // Constructing and moving the containers may allocate (MSVC node
    // containers); an allocation failure is reported as no sandbox.
    try {
        return SyntheticXtsV2{clock, std::move(*matcher), fixture};
    } catch (...) {
        return FixtureError::INVALID_IDENTITY;
    }
}

SyntheticXtsV2::SyntheticXtsV2(const d::Clock& clock, ad::SimulatedMatcher matcher,
                               const XtsFixture& fixture) noexcept
    : clock_{&clock}, matcher_{std::move(matcher)}, fixture_{fixture}
{
}

ExecutionError SyntheticXtsV2::latch(ExecutionError error) noexcept
{
    if (!failure_) {
        failure_ = error;
    }
    return error;
}

bool SyntheticXtsV2::over_limit(d::Timestamp now)
{
    if (fixture_.rate_limit == RateLimitMode::NONE) {
        return false;
    }
    // An action at time t counts while now < t + window.
    while (!actions_.empty()) {
        const auto expires = actions_.front().checked_add(fixture_.rate_window);
        if (expires && *expires <= now) {
            actions_.pop_front();
            continue;
        }
        break;
    }
    return actions_.size() >= fixture_.max_actions_per_window;
}

ad::OrderScript SyntheticXtsV2::matcher_script(const XtsOrderScript& script, bool rejected) const
{
    ad::OrderScript out;
    out.fate = rejected ? ad::SubmitFate::DELIVERED : script.fate;
    out.on_query = script.on_query;
    out.adversarial = rejected ? false : script.adversarial;
    if (rejected) {
        out.on_submit = {
            ad::ScriptedEvent::signal(fixture_.response_latency, d::OrderEventType::REJECT)};
    } else {
        out.on_submit = script.on_submit;  // Latency added by script_order().
    }
    if (out.fate == ad::SubmitFate::REQUEST_LOST) {
        return out;  // The venue never holds the order: no cancel responses.
    }
    switch (fixture_.cancel) {
    case CancelMode::CONFIRM:
        out.on_cancel = std::vector<ad::ScriptedEvent>{ad::ScriptedEvent::signal(
            fixture_.response_latency, d::OrderEventType::CANCEL_CONFIRMED)};
        break;
    case CancelMode::REJECT:
        out.on_cancel = std::vector<ad::ScriptedEvent>{ad::ScriptedEvent::signal(
            fixture_.response_latency, d::OrderEventType::CANCEL_REJECTED)};
        break;
    case CancelMode::SILENT:
        out.on_cancel = std::vector<ad::ScriptedEvent>{ad::ScriptedEvent::signal(
            fixture_.response_latency, d::OrderEventType::CANCEL_CONFIRMED)};
        out.cancel_fate = ad::CancelFate::RESPONSES_LOST;
        break;
    }
    return out;
}

std::optional<ExecutionError> SyntheticXtsV2::script_order(d::OrderId client_order_id,
                                                           XtsOrderScript script) noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    if (!client_order_id.is_valid()) {
        return ExecutionError::UNKNOWN_ORDER;
    }
    const std::uint64_t id = client_order_id.value();
    try {
        if (scripts_.contains(id) || submitted_at_.contains(id)) {
            return ExecutionError::SCRIPT_DUPLICATE;
        }
        auto on_submit = delayed(script.on_submit, fixture_.response_latency);
        if (!on_submit) {
            return ExecutionError::TIME_OVERFLOW;
        }
        script.on_submit = std::move(*on_submit);
        scripts_.insert_or_assign(id, std::move(script));
        return std::nullopt;
    } catch (...) {
        return latch(ExecutionError::RESOURCE_EXHAUSTED);
    }
}

std::optional<ExecutionError> SyntheticXtsV2::submit(const d::ExecutionRequest& request) noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    const std::uint64_t id = request.client_order_id().value();
    try {
        if (submitted_at_.contains(id)) {
            return ExecutionError::DUPLICATE_CLIENT_ORDER_ID;
        }
        const auto script = scripts_.find(id);
        if (script == scripts_.end()) {
            return ExecutionError::SCRIPT_MISSING;
        }
        const d::Timestamp now = clock_->now();
        const bool over = over_limit(now);
        if (over && fixture_.rate_limit == RateLimitMode::REFUSE_CALL) {
            ++counters_.submits_refused_by_rate_limit;
            return ExecutionError::VENUE_UNREACHABLE;
        }
        const auto registered = registered_.find(id);
        if (registered == registered_.end()) {
            if (const auto error = matcher_.script_order(request.client_order_id(),
                                                         matcher_script(script->second, over))) {
                return error;
            }
            registered_.insert_or_assign(id, over);
        } else if (registered->second != over) {
            return ExecutionError::SCRIPT_DUPLICATE;
        }
        if (const auto error = matcher_.submit(request)) {
            return error;
        }
        // Accepted: the venue counts the action and holds the order.
        scripts_.erase(script);
        submitted_at_.insert_or_assign(id, now);
        actions_.push_back(now);
        ++counters_.submits_accepted;
        if (over) {
            ++counters_.orders_rejected_by_rate_limit;
        }
        return std::nullopt;
    } catch (...) {
        return latch(ExecutionError::RESOURCE_EXHAUSTED);
    }
}

std::optional<ExecutionError> SyntheticXtsV2::request_cancel(d::OrderId client_order_id) noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    try {
        const d::Timestamp now = clock_->now();
        if (over_limit(now)) {
            ++counters_.cancels_refused_by_rate_limit;
            return ExecutionError::VENUE_UNREACHABLE;
        }
        if (const auto error = matcher_.request_cancel(client_order_id)) {
            return error;
        }
        actions_.push_back(now);
        ++counters_.cancels_accepted;
        return std::nullopt;
    } catch (...) {
        return latch(ExecutionError::RESOURCE_EXHAUSTED);
    }
}

std::optional<d::OrderEvent> SyntheticXtsV2::with_fill_id(const d::OrderEvent& event)
{
    const std::uint64_t order = event.client_order_id().value();
    std::uint64_t number = 1;
    if (fixture_.fill_ids == FillIdMode::PER_FILL) {
        auto& numbers = fill_numbers_[order];
        const auto known = numbers.find(event.header().id().value());
        if (known != numbers.end()) {
            number = known->second;  // A redelivery keeps its identifier.
        } else {
            number = numbers.size() + 1u;
            numbers.insert_or_assign(event.header().id().value(), number);
        }
    }
    const auto fill_id =
        d::VenueFillId::create("XTS-TRD-" + std::to_string(order) + "-" + std::to_string(number));
    if (!fill_id) {
        return std::nullopt;
    }
    const auto out = d::OrderEvent::create(
        event.header(), event.client_order_id(), event.external_order_id(), event.type(),
        event.fill_quantity(), event.fill_price(), event.event_time(), *fill_id);
    if (!out.has_value()) {
        return std::nullopt;
    }
    return out.value();
}

EventBatch SyntheticXtsV2::advance_to(d::Timestamp now) noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    EventBatch batch = matcher_.advance_to(now);
    if (!batch.has_value()) {
        return batch;
    }
    try {
        std::vector<d::OrderEvent> events;
        events.reserve(batch.events().size());
        XtsCounters counters = counters_;
        for (const d::OrderEvent& event : batch.events()) {
            if (!d::is_fill(event.type())) {
                events.push_back(event);
                continue;
            }
            ++counters.fills_delivered;
            if (fixture_.fill_ids == FillIdMode::ABSENT) {
                events.push_back(event);
                continue;
            }
            const auto identified = with_fill_id(event);
            if (!identified) {
                return latch(ExecutionError::ADAPTER_FAILED);
            }
            events.push_back(*identified);
            ++counters.fill_ids_attached;
        }
        counters_ = counters;
        return EventBatch{std::move(events)};
    } catch (...) {
        return latch(ExecutionError::RESOURCE_EXHAUSTED);
    }
}

o::OrderQueryAnswer SyntheticXtsV2::query_order(d::OrderId client_order_id) noexcept
{
    const d::Timestamp now = clock_->now();
    ++counters_.queries;
    if (failure_) {
        return unavailable(now);
    }
    if (fixture_.query == QueryMode::UNSUPPORTED) {
        ++counters_.queries_unsupported;
        return unavailable(now);
    }
    if (fixture_.query == QueryMode::LAGGING) {
        const auto sent = submitted_at_.find(client_order_id.value());
        if (sent != submitted_at_.end()) {
            const auto visible = sent->second.checked_add(fixture_.query_visibility_lag);
            if (!visible || now < *visible) {
                ++counters_.queries_not_visible;
                return o::OrderQueryAnswer{o::QueryStatus::NOT_FOUND, now, std::nullopt,
                                           d::Quantity{0}};
            }
        }
    }
    const auto answer = matcher_.query_order(client_order_id);
    const auto* got = std::get_if<ad::OrderQueryAnswer>(&answer);
    if (got == nullptr || got->status == ad::QueryStatus::UNAVAILABLE) {
        return unavailable(now);
    }
    if (got->status == ad::QueryStatus::NOT_FOUND || !got->order) {
        return o::OrderQueryAnswer{o::QueryStatus::NOT_FOUND, got->as_of, std::nullopt,
                                   d::Quantity{0}};
    }
    return o::OrderQueryAnswer{o::QueryStatus::FOUND, got->as_of, got->order->state,
                               got->order->filled};
}

std::optional<ExecutionError> SyntheticXtsV2::disconnect() noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    return matcher_.disconnect();
}

std::optional<ExecutionError> SyntheticXtsV2::reconnect() noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    return matcher_.reconnect();
}

std::optional<ExecutionError> SyntheticXtsV2::restart() noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    return matcher_.restart();
}

std::variant<ad::VenueView, ExecutionError> SyntheticXtsV2::query_venue() noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    return matcher_.query_venue();
}

}  // namespace trading_platform::sandbox
