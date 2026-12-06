// Simulated matcher (TPLAT-023; timeout, disconnect, and venue view TPLAT-033). See
// include/trading_platform/adapters/simulated_matcher.hpp for the rules.

#include <trading_platform/adapters/simulated_matcher.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/execution/execution_port.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::adapters {

namespace d = domain;
using execution::EventBatch;
using execution::ExecutionError;

namespace {

// ---------------------------------------------------------------------------
// Encoding helpers
// ---------------------------------------------------------------------------

void put_u8(std::vector<std::uint8_t>& out, std::uint8_t v) { out.push_back(v); }

void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v)
{
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

void put_i64(std::vector<std::uint8_t>& out, std::int64_t v)
{
    // Two's-complement bit pattern (modular conversion, well defined in C++20).
    put_u64(out, static_cast<std::uint64_t>(v));
}

// Adds one length-prefixed event to a running digest.
void hash_event(audit::Sha256& hasher, const std::vector<std::uint8_t>& bytes)
{
    const auto size = static_cast<std::uint32_t>(bytes.size());
    const std::uint8_t prefix[4] = {
        static_cast<std::uint8_t>(size),
        static_cast<std::uint8_t>(size >> 8),
        static_cast<std::uint8_t>(size >> 16),
        static_cast<std::uint8_t>(size >> 24),
    };
    hasher.update(std::span<const std::uint8_t>{prefix});
    hasher.update(std::span<const std::uint8_t>{bytes});
}

// ---------------------------------------------------------------------------
// Script checks
// ---------------------------------------------------------------------------

bool allowed_on_submit(d::OrderEventType type, bool adversarial) noexcept
{
    switch (type) {
    case d::OrderEventType::ACK:
    case d::OrderEventType::REJECT:
    case d::OrderEventType::PARTIAL_FILL:
    case d::OrderEventType::FULL_FILL:
    case d::OrderEventType::CANCEL_CONFIRMED:
    case d::OrderEventType::EXPIRY:
    case d::OrderEventType::SEND_UNKNOWN:
        return true;
    case d::OrderEventType::CANCEL_REJECTED:
        return adversarial;  // A cancel reject the platform did not ask for (TPLAT-031).
    }
    return false;
}

bool allowed_on_cancel(d::OrderEventType type, bool) noexcept
{
    return type == d::OrderEventType::CANCEL_CONFIRMED ||
           type == d::OrderEventType::CANCEL_REJECTED;
}

// Kinds, fill fields, delays, delivery lags, and redeliveries of one list (no
// order terms needed).
bool well_formed(const std::vector<ScriptedEvent>& events, bool adversarial,
                 bool (*allowed)(d::OrderEventType, bool))
{
    std::optional<d::Duration> previous;
    for (const ScriptedEvent& e : events) {
        if (!allowed(e.type, adversarial)) {
            return false;
        }
        const bool fields_ok = d::is_fill(e.type)
                                   ? e.fill_quantity.is_positive() && e.fill_price.has_value()
                                   : e.fill_quantity.is_zero() && !e.fill_price.has_value();
        if (!fields_ok || e.delay.is_negative() || (previous && e.delay < *previous)) {
            return false;
        }
        // TPLAT-031: only an adversarial script lags or redelivers.
        const bool delivery_ok =
            adversarial ? !e.delivery_lag.is_negative() &&
                              (!e.redeliver_after || d::Duration{0} < *e.redeliver_after)
                        : e.delivery_lag == d::Duration{0} && !e.redeliver_after.has_value();
        if (!delivery_ok) {
            return false;
        }
        previous = e.delay;
    }
    return true;
}

// The fates' constraints on the lists (TPLAT-033, TPLAT-031).
bool fate_allowed(const OrderScript& script) noexcept
{
    if (script.cancel_fate == CancelFate::RESPONSES_LOST) {
        if (!script.on_cancel.has_value()) {
            return false;
        }
    } else if (script.cancel_fate != CancelFate::DELIVERED) {
        return false;
    }
    switch (script.fate) {
    case SubmitFate::DELIVERED:
        return true;
    case SubmitFate::RESPONSES_LOST:
        for (const ScriptedEvent& e : script.on_submit) {
            if (e.type == d::OrderEventType::SEND_UNKNOWN) {
                return false;
            }
        }
        return true;
    case SubmitFate::REQUEST_LOST:
        return script.on_submit.empty() && !script.on_cancel.has_value();
    }
    return false;
}

// Query faults: a positive age for STALE, zero for the others (TPLAT-031).
bool queries_well_formed(const std::vector<ScriptedQuery>& queries) noexcept
{
    for (const ScriptedQuery& q : queries) {
        switch (q.fault) {
        case QueryFault::NONE:
        case QueryFault::NOT_FOUND:
        case QueryFault::UNAVAILABLE:
            if (q.age != d::Duration{0}) {
                return false;
            }
            break;
        case QueryFault::STALE:
            if (!(d::Duration{0} < q.age)) {
                return false;
            }
            break;
        default:
            return false;
        }
    }
    return true;
}

// Fills of the on_submit list against the order terms, in script order.
std::optional<ExecutionError> check_fills(const std::vector<ScriptedEvent>& events,
                                          const d::OrderTerms& terms) noexcept
{
    d::Quantity cumulative{0};
    for (const ScriptedEvent& e : events) {
        if (!d::is_fill(e.type)) {
            continue;
        }
        const d::Price price = *e.fill_price;
        if (price <= d::Price::from_units(0)) {
            return ExecutionError::FILL_PRICE_INVALID;
        }
        if (terms.type() == d::OrderType::LIMIT) {
            const d::Price limit = *terms.limit_price();
            const bool within = terms.side() == d::Side::BUY ? price <= limit : price >= limit;
            if (!within) {
                return ExecutionError::FILL_PRICE_INVALID;
            }
        }
        const auto next = cumulative.checked_add(e.fill_quantity);
        if (!next || *next > terms.quantity()) {
            return ExecutionError::FILL_EXCEEDS_QUANTITY;
        }
        const bool completes = *next == terms.quantity();
        if (completes != (e.type == d::OrderEventType::FULL_FILL)) {
            return ExecutionError::FILL_TYPE_MISMATCH;
        }
        cumulative = *next;
    }
    return std::nullopt;
}

}  // namespace

// ---------------------------------------------------------------------------
// Encoding and digest
// ---------------------------------------------------------------------------

std::vector<std::uint8_t> encode_order_event(const d::OrderEvent& event)
{
    std::vector<std::uint8_t> out;
    out.reserve(128);
    put_u8(out, order_event_encoding_version);
    put_u64(out, event.header().id().value());
    put_u64(out, event.header().producer().value());
    put_u64(out, event.header().sequence().value());
    put_i64(out, event.header().produced_at().nanoseconds_since_epoch());
    put_u64(out, event.client_order_id().value());
    if (event.external_order_id()) {
        const auto text = event.external_order_id()->view();
        put_u8(out, 1);
        // ExternalOrderId holds at most 64 characters, so the length fits.
        put_u8(out, static_cast<std::uint8_t>(text.size()));
        for (const char c : text) {
            put_u8(out, static_cast<std::uint8_t>(c));
        }
    } else {
        put_u8(out, 0);
    }
    put_u8(out, static_cast<std::uint8_t>(event.type()));
    put_i64(out, event.fill_quantity().value());
    if (event.fill_price()) {
        put_u8(out, 1);
        put_i64(out, event.fill_price()->units());
    } else {
        put_u8(out, 0);
    }
    put_i64(out, event.event_time().nanoseconds_since_epoch());
    return out;
}

std::optional<d::Sha256Digest> event_sequence_digest(std::span<const d::OrderEvent> events)
{
    audit::Sha256 hasher;
    for (const d::OrderEvent& event : events) {
        hash_event(hasher, encode_order_event(event));
    }
    return hasher.finish();
}

// ---------------------------------------------------------------------------
// SimulatedMatcher
// ---------------------------------------------------------------------------

std::optional<SimulatedMatcher> SimulatedMatcher::create(const d::Clock& clock,
                                                         SimulatedMatcherIdentity identity) noexcept
{
    if (!identity.producer.is_valid() || !identity.first_event_id.is_valid() ||
        !identity.first_sequence.is_valid()) {
        return std::nullopt;
    }
    // Constructing and moving the maps may allocate (MSVC node containers).
    try {
        return SimulatedMatcher{clock, identity};
    } catch (...) {
        return std::nullopt;
    }
}

SimulatedMatcher::SimulatedMatcher(const d::Clock& clock,
                                   SimulatedMatcherIdentity identity) noexcept
    : clock_{&clock}, producer_{identity.producer}, next_event_id_{identity.first_event_id.value()},
      next_sequence_{identity.first_sequence}, next_action_{std::uint64_t{1}}
{
}

ExecutionError SimulatedMatcher::latch(ExecutionError error) noexcept
{
    if (!failure_) {
        failure_ = error;
    }
    return error;
}

std::optional<ExecutionError> SimulatedMatcher::observe(d::Timestamp now) noexcept
{
    if (latest_time_ && now < *latest_time_) {
        return latch(ExecutionError::CLOCK_REGRESSION);
    }
    latest_time_ = now;
    return std::nullopt;
}

std::optional<ExecutionError>
SimulatedMatcher::schedule(d::Timestamp at, std::uint64_t action, d::OrderId client_order_id,
                           const std::optional<d::ExternalOrderId>& external_order_id,
                           const std::vector<ScriptedEvent>& events, bool deliver,
                           std::map<PendingKey, PendingEvent>& pending,
                           std::map<PendingKey, VenueEvent>& venue) const
{
    if (events.size() > std::numeric_limits<std::uint32_t>::max()) {
        return ExecutionError::SCRIPT_MALFORMED;
    }
    for (std::size_t i = 0; i < events.size(); ++i) {
        const ScriptedEvent& e = events[i];
        const auto index = static_cast<std::uint32_t>(i);
        // Venue time, delivery time, and redelivery time, all checked even
        // when nothing is delivered.
        const auto due = at.checked_add(e.delay);
        const auto delivered = due ? due->checked_add(e.delivery_lag) : std::nullopt;
        if (!due || !delivered) {
            return ExecutionError::TIME_OVERFLOW;
        }
        std::optional<d::Timestamp> again;
        if (e.redeliver_after) {
            again = delivered->checked_add(*e.redeliver_after);
            if (!again) {
                return ExecutionError::TIME_OVERFLOW;
            }
        }
        std::optional<d::ExternalOrderId> external = external_order_id;
        if (e.type == d::OrderEventType::SEND_UNKNOWN) {
            external.reset();
        }
        venue.emplace(PendingKey{*due, action, index, 0}, VenueEvent{client_order_id, e});
        if (deliver) {
            pending.emplace(PendingKey{*delivered, action, index, 0},
                            PendingEvent{client_order_id, external, e, *due});
            if (again) {
                pending.emplace(PendingKey{*again, action, index, 1},
                                PendingEvent{client_order_id, external, e, *due});
            }
        }
    }
    return std::nullopt;
}

std::optional<std::map<std::uint64_t, SimulatedMatcher::Book>>
SimulatedMatcher::venue_book(d::Timestamp as_of) const
{
    std::map<std::uint64_t, Book> book;
    for (const auto& [id, order] : orders_) {
        if (order.received && !(as_of < order.received_at)) {
            book.emplace(id, Book{d::OrderState::ACKNOWLEDGED, d::Quantity{0}});
        }
    }
    for (auto it = venue_log_.begin(); it != venue_log_.end() && !(as_of < it->first.time); ++it) {
        const std::uint64_t id = it->second.client_order_id.value();
        const auto entry = book.find(id);
        if (entry == book.end()) {
            // Unreachable: an order has no venue event before it arrives.
            return std::nullopt;
        }
        Book& b = entry->second;
        const ScriptedEvent& e = it->second.scripted;
        switch (e.type) {
        case d::OrderEventType::PARTIAL_FILL:
        case d::OrderEventType::FULL_FILL: {
            const d::Quantity ordered = orders_.at(id).ordered;
            const auto next = b.filled.checked_add(e.fill_quantity);
            if (!next || *next > ordered) {
                // Unreachable: submit() checked the fills against the terms.
                return std::nullopt;
            }
            b.filled = *next;
            if (*next == ordered) {
                b.state = d::OrderState::FILLED;
            } else if (b.state == d::OrderState::ACKNOWLEDGED) {
                b.state = d::OrderState::PARTIALLY_FILLED;
            }
            break;
        }
        case d::OrderEventType::REJECT:
            b.state = d::OrderState::REJECTED;
            break;
        case d::OrderEventType::CANCEL_CONFIRMED:
            b.state = d::OrderState::CANCELLED;
            break;
        case d::OrderEventType::EXPIRY:
            b.state = d::OrderState::EXPIRED;
            break;
        case d::OrderEventType::ACK:
        case d::OrderEventType::CANCEL_REJECTED:
        case d::OrderEventType::SEND_UNKNOWN:
            break;
        }
    }
    return book;
}

std::optional<ExecutionError> SimulatedMatcher::script_order(d::OrderId client_order_id,
                                                             OrderScript script) noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    if (!client_order_id.is_valid()) {
        return ExecutionError::UNKNOWN_ORDER;
    }
    const std::uint64_t key = client_order_id.value();
    if (scripts_.contains(key) || orders_.contains(key)) {
        return ExecutionError::SCRIPT_DUPLICATE;
    }
    try {
        const bool adversarial = script.adversarial;
        if (!well_formed(script.on_submit, adversarial, allowed_on_submit) ||
            (script.on_cancel && !well_formed(*script.on_cancel, adversarial, allowed_on_cancel)) ||
            !fate_allowed(script) || !queries_well_formed(script.on_query)) {
            return ExecutionError::SCRIPT_MALFORMED;
        }
        // The query faults are kept apart: they apply whether or not the
        // order is ever submitted. Both emplaces happen or neither does.
        QueryFaults faults{std::move(script.on_query), 0};
        script.on_query.clear();
        const auto placed = queries_.emplace(key, std::move(faults)).first;
        try {
            scripts_.emplace(key, std::move(script));
        } catch (...) {
            queries_.erase(placed);
            throw;
        }
    } catch (...) {
        return latch(ExecutionError::RESOURCE_EXHAUSTED);
    }
    return std::nullopt;
}

std::optional<ExecutionError> SimulatedMatcher::submit(const d::ExecutionRequest& request) noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (const auto error = observe(now)) {
        return error;
    }
    if (!connected_) {
        return ExecutionError::VENUE_UNREACHABLE;
    }
    if (!(now < request.expires_at())) {
        return ExecutionError::REQUEST_EXPIRED;
    }
    const std::uint64_t key = request.client_order_id().value();
    if (orders_.contains(key)) {
        return ExecutionError::DUPLICATE_CLIENT_ORDER_ID;
    }
    const auto script = scripts_.find(key);
    if (script == scripts_.end()) {
        return ExecutionError::SCRIPT_MISSING;
    }
    if (const auto error = check_fills(script->second.on_submit, request.terms())) {
        return error;
    }
    if (!next_action_) {
        return latch(ExecutionError::IDENTITY_EXHAUSTED);
    }
    const std::uint64_t action = *next_action_;
    try {
        const auto external = d::ExternalOrderId::create("SIM-" + std::to_string(action));
        if (!external) {
            return latch(ExecutionError::ADAPTER_FAILED);
        }
        const SubmitFate fate = script->second.fate;
        std::map<PendingKey, PendingEvent> scheduled;
        std::map<PendingKey, VenueEvent> venue;
        if (const auto error =
                schedule(now, action, request.client_order_id(), external, script->second.on_submit,
                         fate == SubmitFate::DELIVERED, scheduled, venue)) {
            return error;
        }
        const d::OrderTerms& terms = request.terms();
        // The emplace is the last step that can throw; merging the scheduled
        // nodes and erasing the script do not allocate.
        orders_.emplace(key, AcceptedOrder{external, script->second.on_cancel, false,
                                           terms.instrument(), terms.side(), terms.quantity(),
                                           fate != SubmitFate::REQUEST_LOST, now,
                                           script->second.cancel_fate});
        pending_.merge(scheduled);
        venue_log_.merge(venue);
        scripts_.erase(script);
    } catch (...) {
        return latch(ExecutionError::RESOURCE_EXHAUSTED);
    }
    next_action_ = action == std::numeric_limits<std::uint64_t>::max()
                       ? std::nullopt
                       : std::optional<std::uint64_t>{action + 1u};
    return std::nullopt;
}

std::optional<ExecutionError> SimulatedMatcher::request_cancel(d::OrderId client_order_id) noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (const auto error = observe(now)) {
        return error;
    }
    if (!connected_) {
        return ExecutionError::VENUE_UNREACHABLE;
    }
    const auto order = orders_.find(client_order_id.value());
    if (!client_order_id.is_valid() || order == orders_.end()) {
        return ExecutionError::UNKNOWN_ORDER;
    }
    if (order->second.cancel_requested) {
        return ExecutionError::DUPLICATE_CANCEL;
    }
    if (!order->second.on_cancel) {
        return ExecutionError::CANCEL_NOT_SCRIPTED;
    }
    if (!next_action_) {
        return latch(ExecutionError::IDENTITY_EXHAUSTED);
    }
    const std::uint64_t action = *next_action_;
    try {
        std::map<PendingKey, PendingEvent> scheduled;
        std::map<PendingKey, VenueEvent> venue;
        if (const auto error =
                schedule(now, action, client_order_id, order->second.external_order_id,
                         *order->second.on_cancel,
                         order->second.cancel_fate == CancelFate::DELIVERED, scheduled, venue)) {
            return error;
        }
        pending_.merge(scheduled);
        venue_log_.merge(venue);
    } catch (...) {
        return latch(ExecutionError::RESOURCE_EXHAUSTED);
    }
    order->second.cancel_requested = true;
    next_action_ = action == std::numeric_limits<std::uint64_t>::max()
                       ? std::nullopt
                       : std::optional<std::uint64_t>{action + 1u};
    return std::nullopt;
}

EventBatch SimulatedMatcher::advance_to(d::Timestamp now) noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    if (const auto error = observe(now)) {
        return *error;
    }
    if (!connected_) {
        return ExecutionError::VENUE_UNREACHABLE;
    }
    try {
        std::vector<d::OrderEvent> events;
        audit::Sha256 hasher = hasher_;
        std::optional<std::uint64_t> event_id = next_event_id_;
        std::optional<d::SequenceNumber> sequence = next_sequence_;
        auto redeliveries = redeliveries_;
        std::uint64_t lost = 0;

        auto due_end = pending_.begin();
        for (; due_end != pending_.end() && !(now < due_end->first.time); ++due_end) {
            const PendingKey& key = due_end->first;
            const PendingEvent& p = due_end->second;
            const std::pair<std::uint64_t, std::uint32_t> slot{key.action, key.index};
            if (key.copy != 0) {
                // A redelivery repeats the first delivery exactly (TPLAT-031);
                // if that was lost, so is this.
                const auto first = redeliveries.find(slot);
                if (first == redeliveries.end()) {
                    ++lost;
                    continue;
                }
                hash_event(hasher, encode_order_event(first->second));
                events.push_back(first->second);
                redeliveries.erase(first);
                continue;
            }
            if (!event_id || !sequence) {
                return latch(ExecutionError::IDENTITY_EXHAUSTED);
            }
            const auto header =
                d::ContractHeader::create(d::ContractId{*event_id}, producer_, *sequence, key.time);
            if (!header.has_value()) {
                return latch(ExecutionError::ADAPTER_FAILED);
            }
            const auto event = d::OrderEvent::create(
                header.value(), p.client_order_id, p.external_order_id, p.scripted.type,
                p.scripted.fill_quantity, p.scripted.fill_price, p.venue_time);
            if (!event.has_value()) {
                return latch(ExecutionError::ADAPTER_FAILED);
            }
            hash_event(hasher, encode_order_event(event.value()));
            events.push_back(event.value());
            if (p.scripted.redeliver_after) {
                redeliveries.insert_or_assign(slot, event.value());
            }
            event_id = *event_id == std::numeric_limits<std::uint64_t>::max()
                           ? std::nullopt
                           : std::optional<std::uint64_t>{*event_id + 1u};
            sequence = sequence->next();
        }

        // Commit only after every event of the batch was built.
        pending_.erase(pending_.begin(), due_end);
        redeliveries_ = std::move(redeliveries);
        hasher_ = hasher;
        next_event_id_ = event_id;
        next_sequence_ = sequence;
        events_returned_ += events.size();
        events_lost_ += lost;
        return EventBatch{std::move(events)};
    } catch (...) {
        return latch(ExecutionError::RESOURCE_EXHAUSTED);
    }
}

EventBatch SimulatedMatcher::step() noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    return advance_to(clock_->now());
}

// ---------------------------------------------------------------------------
// Disconnect and the venue's view (TPLAT-033)
// ---------------------------------------------------------------------------

std::optional<ExecutionError> SimulatedMatcher::disconnect() noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    if (const auto error = observe(clock_->now())) {
        return error;
    }
    if (!connected_) {
        return ExecutionError::SCRIPT_MALFORMED;
    }
    connected_ = false;
    return std::nullopt;
}

std::optional<ExecutionError> SimulatedMatcher::reconnect() noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (const auto error = observe(now)) {
        return error;
    }
    if (connected_) {
        return ExecutionError::SCRIPT_MALFORMED;
    }
    // Responses that fell due while the connection was down, or were not
    // collected before it dropped, are lost. Erasing does not allocate.
    std::uint64_t lost = 0;
    auto due_end = pending_.begin();
    for (; due_end != pending_.end() && !(now < due_end->first.time); ++due_end) {
        ++lost;
        if (due_end->first.copy != 0) {
            // A lost redelivery no longer needs its first delivery.
            redeliveries_.erase({due_end->first.action, due_end->first.index});
        }
    }
    pending_.erase(pending_.begin(), due_end);
    events_lost_ += lost;
    connected_ = true;
    return std::nullopt;
}

std::variant<VenueView, ExecutionError> SimulatedMatcher::query_venue() noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (const auto error = observe(now)) {
        return *error;
    }
    if (!connected_) {
        return ExecutionError::VENUE_UNREACHABLE;
    }
    try {
        const auto book = venue_book(now);
        if (!book) {
            return latch(ExecutionError::ADAPTER_FAILED);
        }

        VenueView view{now, {}, {}};
        std::map<std::uint64_t, d::Quantity> net;
        for (const auto& [id, b] : *book) {
            const AcceptedOrder& order = orders_.at(id);
            view.orders.push_back(VenueOrder{d::OrderId{id}, order.instrument, order.side,
                                             order.ordered, b.state, b.filled});
            if (b.filled.is_zero()) {
                continue;
            }
            const auto signed_fill = order.side == d::Side::BUY
                                         ? std::optional<d::Quantity>{b.filled}
                                         : b.filled.checked_negate();
            auto& position =
                net.try_emplace(order.instrument.value(), d::Quantity{0}).first->second;
            const auto sum = signed_fill ? position.checked_add(*signed_fill) : std::nullopt;
            if (!sum) {
                return latch(ExecutionError::ADAPTER_FAILED);
            }
            position = *sum;
        }
        for (const auto& [instrument, quantity] : net) {
            view.positions.push_back(VenuePosition{d::InstrumentId{instrument}, quantity});
        }
        return view;
    } catch (...) {
        return latch(ExecutionError::RESOURCE_EXHAUSTED);
    }
}

// ---------------------------------------------------------------------------
// Order queries and restart (TPLAT-031)
// ---------------------------------------------------------------------------

std::variant<OrderQueryAnswer, ExecutionError>
SimulatedMatcher::query_order(d::OrderId client_order_id) noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (const auto error = observe(now)) {
        return *error;
    }
    if (!connected_) {
        return ExecutionError::VENUE_UNREACHABLE;
    }
    if (!client_order_id.is_valid()) {
        return ExecutionError::UNKNOWN_ORDER;
    }
    const std::uint64_t key = client_order_id.value();
    const auto faults = queries_.find(key);
    const ScriptedQuery query =
        faults != queries_.end() && faults->second.used < faults->second.faults.size()
            ? faults->second.faults[faults->second.used]
            : ScriptedQuery::of(QueryFault::NONE);
    d::Timestamp as_of = now;
    if (query.fault == QueryFault::STALE) {
        // The age is positive (script_order()), so negating it cannot overflow.
        const auto earlier = now.checked_add(d::Duration{-query.age.nanoseconds()});
        if (!earlier) {
            return ExecutionError::TIME_OVERFLOW;
        }
        as_of = *earlier;
    }
    try {
        OrderQueryAnswer answer{QueryStatus::NOT_FOUND, as_of, std::nullopt};
        if (query.fault == QueryFault::UNAVAILABLE) {
            answer.status = QueryStatus::UNAVAILABLE;
        } else if (query.fault != QueryFault::NOT_FOUND) {
            const auto book = venue_book(as_of);
            if (!book) {
                return latch(ExecutionError::ADAPTER_FAILED);
            }
            const auto entry = book->find(key);
            if (entry != book->end()) {
                const AcceptedOrder& order = orders_.at(key);
                answer.status = QueryStatus::FOUND;
                answer.order =
                    VenueOrder{client_order_id, order.instrument,    order.side,
                               order.ordered,   entry->second.state, entry->second.filled};
            }
        }
        // Using up the fault does not allocate.
        if (faults != queries_.end() && faults->second.used < faults->second.faults.size()) {
            ++faults->second.used;
        }
        return answer;
    } catch (...) {
        return latch(ExecutionError::RESOURCE_EXHAUSTED);
    }
}

std::optional<ExecutionError> SimulatedMatcher::restart() noexcept
{
    if (failure_) {
        return ExecutionError::ADAPTER_FAILED;
    }
    if (const auto error = observe(clock_->now())) {
        return error;
    }
    // Every undelivered event is lost; the venue log is untouched, so the
    // venue keeps applying them. Clearing does not allocate.
    events_lost_ += pending_.size();
    pending_.clear();
    redeliveries_.clear();
    connected_ = true;
    return std::nullopt;
}

std::optional<d::Sha256Digest> SimulatedMatcher::digest() const noexcept
{
    audit::Sha256 hasher = hasher_;
    return hasher.finish();
}

}  // namespace trading_platform::adapters
