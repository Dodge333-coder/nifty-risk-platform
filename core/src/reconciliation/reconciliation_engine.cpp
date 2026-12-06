// Reconciliation engine (TPLAT-033). See
// include/trading_platform/reconciliation/reconciliation_engine.hpp for the
// rules.

#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/order_state_machine.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/reconciliation/reconciliation_engine.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace trading_platform::reconciliation {

namespace d = domain;
using Error = ReconciliationError;

namespace {

// ---------------------------------------------------------------------------
// Encoding helpers
// ---------------------------------------------------------------------------

void put_u8(std::vector<std::uint8_t>& out, std::uint8_t v) { out.push_back(v); }

void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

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

// ---------------------------------------------------------------------------
// View checks
// ---------------------------------------------------------------------------

// Not yet handed to the adapter: nothing about it can exist externally.
bool before_send(d::OrderState state) noexcept
{
    return state == d::OrderState::INTENT_RECEIVED || state == d::OrderState::RMS_REJECTED ||
           state == d::OrderState::RISK_APPROVED;
}

bool same_terms(const OrderRecord& a, const OrderRecord& b) noexcept
{
    return a.instrument == b.instrument && a.side == b.side && a.ordered == b.ordered;
}

bool record_valid(const OrderRecord& r) noexcept
{
    return r.client_order_id.is_valid() && r.instrument.is_valid() && r.ordered.is_positive() &&
           !r.filled.is_negative() && r.filled <= r.ordered;
}

// The age rule for one as_of.
std::optional<Error> check_time(d::Timestamp as_of, d::Timestamp now, d::Duration max_age) noexcept
{
    if (now < as_of) {
        return Error::VIEW_FROM_FUTURE;
    }
    const auto age = now.checked_since(as_of);
    if (!age || max_age < *age) {
        return Error::VIEW_STALE;
    }
    return std::nullopt;
}

// Every rule of one view. May throw std::bad_alloc.
std::optional<Error> check_view(const StateView& view, d::PositionSource kind, d::Timestamp now,
                                d::Duration max_age)
{
    if (!view.source.is_valid()) {
        return Error::VIEW_INVALID;
    }
    std::set<std::uint64_t> ids;
    for (const OrderRecord& r : view.orders) {
        if (!record_valid(r) || !ids.insert(r.client_order_id.value()).second) {
            return Error::VIEW_INVALID;
        }
        if (kind == d::PositionSource::EXTERNAL && !d::is_resolution_target(r.state)) {
            return Error::VIEW_INVALID;
        }
    }
    std::set<std::uint64_t> instruments;
    for (const d::PositionSnapshot& p : view.positions) {
        if (p.source() != kind || !p.instrument().is_valid() ||
            !instruments.insert(p.instrument().value()).second) {
            return Error::VIEW_INVALID;
        }
    }
    if (const auto error = check_time(view.as_of, now, max_age)) {
        return error;
    }
    for (const d::PositionSnapshot& p : view.positions) {
        if (const auto error = check_time(p.as_of(), now, max_age)) {
            return error;
        }
    }
    return std::nullopt;
}

d::Discrepancy discrepancy(d::InstrumentId instrument, d::DiscrepancyKind kind,
                           d::Quantity internal, d::Quantity external) noexcept
{
    return d::Discrepancy{instrument, kind, internal, external};
}

// Order discrepancies, in client order ID order. May throw std::bad_alloc.
void compare_orders(const StateView& internal, const StateView& external,
                    std::vector<d::Discrepancy>& out)
{
    std::map<std::uint64_t, std::pair<const OrderRecord*, const OrderRecord*>> both;
    for (const OrderRecord& r : internal.orders) {
        both[r.client_order_id.value()].first = &r;
    }
    for (const OrderRecord& r : external.orders) {
        both[r.client_order_id.value()].second = &r;
    }
    const d::Quantity zero{0};
    for (const auto& [id, pair] : both) {
        const OrderRecord* in = pair.first;
        const OrderRecord* ex = pair.second;
        if (ex == nullptr) {
            if (!before_send(in->state)) {
                out.push_back(discrepancy(in->instrument,
                                          d::DiscrepancyKind::ORDER_MISSING_EXTERNALLY, in->ordered,
                                          zero));
            }
            continue;
        }
        if (in == nullptr) {
            out.push_back(discrepancy(ex->instrument, d::DiscrepancyKind::ORDER_MISSING_INTERNALLY,
                                      zero, ex->ordered));
            continue;
        }
        if (!same_terms(*in, *ex)) {
            out.push_back(discrepancy(in->instrument, d::DiscrepancyKind::ORDER_STATE_MISMATCH,
                                      in->ordered, ex->ordered));
            continue;
        }
        if (in->filled != ex->filled) {
            out.push_back(discrepancy(in->instrument, d::DiscrepancyKind::FILL_MISMATCH, in->filled,
                                      ex->filled));
        }
        // Only a settled internal state equal to the venue's matches; a
        // never-sent, in-flight, or unresolved order does not.
        if (!d::is_resolution_target(in->state) || in->state != ex->state) {
            out.push_back(discrepancy(in->instrument, d::DiscrepancyKind::ORDER_STATE_MISMATCH,
                                      in->filled, ex->filled));
        }
    }
}

// Position discrepancies, in instrument order. May throw std::bad_alloc.
void compare_positions(const StateView& internal, const StateView& external,
                       std::vector<d::Discrepancy>& out)
{
    const d::Quantity zero{0};
    std::map<std::uint64_t, std::pair<d::Quantity, d::Quantity>> both;
    for (const d::PositionSnapshot& p : internal.positions) {
        both.try_emplace(p.instrument().value(), zero, zero).first->second.first = p.net_position();
    }
    for (const d::PositionSnapshot& p : external.positions) {
        both.try_emplace(p.instrument().value(), zero, zero).first->second.second =
            p.net_position();
    }
    for (const auto& [instrument, pair] : both) {
        if (pair.first != pair.second) {
            out.push_back(discrepancy(d::InstrumentId{instrument},
                                      d::DiscrepancyKind::POSITION_MISMATCH, pair.first,
                                      pair.second));
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// ReconciliationEngine
// ---------------------------------------------------------------------------

std::optional<ReconciliationEngine>
ReconciliationEngine::create(const d::Clock& clock, EngineIdentity identity,
                             ReconciliationPolicy policy) noexcept
{
    if (!identity.producer.is_valid() || !identity.first_contract_id.is_valid() ||
        !identity.first_sequence.is_valid() || policy.max_view_age.is_negative()) {
        return std::nullopt;
    }
    return ReconciliationEngine{clock, identity, policy};
}

ReconciliationEngine::ReconciliationEngine(const d::Clock& clock, EngineIdentity identity,
                                           ReconciliationPolicy policy) noexcept
    : clock_{&clock}, producer_{identity.producer}, policy_{policy},
      next_contract_id_{identity.first_contract_id.value()}, next_sequence_{identity.first_sequence}
{
}

ReconciliationError ReconciliationEngine::latch(ReconciliationError error) noexcept
{
    if (!failure_) {
        failure_ = error;
    }
    return error;
}

ReconciliationOutcome
ReconciliationEngine::reconcile(const StateView& internal,
                                const std::optional<StateView>& external) noexcept
{
    if (failure_) {
        return Error::ENGINE_FAILED;
    }
    const d::Timestamp now = clock_->now();
    if (latest_time_ && now < *latest_time_) {
        return latch(Error::CLOCK_REGRESSION);
    }
    latest_time_ = now;
    if (!external) {
        return Error::EXTERNAL_UNAVAILABLE;
    }
    try {
        return evaluate(internal, *external, now);
    } catch (...) {
        return latch(Error::RESOURCE_EXHAUSTED);
    }
}

ReconciliationOutcome ReconciliationEngine::evaluate(const StateView& internal,
                                                     const StateView& external, d::Timestamp now)
{
    if (internal.source == external.source) {
        return Error::VIEW_INVALID;
    }
    if (const auto error =
            check_view(internal, d::PositionSource::INTERNAL, now, policy_.max_view_age)) {
        return *error;
    }
    if (const auto error =
            check_view(external, d::PositionSource::EXTERNAL, now, policy_.max_view_age)) {
        return *error;
    }

    std::vector<d::Discrepancy> details;
    compare_orders(internal, external, details);
    compare_positions(internal, external, details);

    if (!next_contract_id_ || !next_sequence_) {
        return latch(Error::IDENTITY_EXHAUSTED);
    }
    const auto header = d::ContractHeader::create(d::ContractId{*next_contract_id_}, producer_,
                                                  *next_sequence_, now);
    if (!header.has_value()) {
        return latch(Error::ENGINE_FAILED);
    }
    const d::ReconciliationStatus status =
        details.empty() ? d::ReconciliationStatus::MATCH : d::ReconciliationStatus::MISMATCH;
    auto result = d::ReconciliationResult::create(header.value(), status, std::move(details),
                                                  internal.source, external.source, now);
    if (!result.has_value()) {
        return Error::VIEW_INVALID;
    }

    // Commit: the result is complete.
    next_contract_id_ = *next_contract_id_ == std::numeric_limits<std::uint64_t>::max()
                            ? std::nullopt
                            : std::optional<std::uint64_t>{*next_contract_id_ + 1u};
    next_sequence_ = next_sequence_->next();
    ++results_produced_;
    return result.value();
}

// ---------------------------------------------------------------------------
// Trading state machine input
// ---------------------------------------------------------------------------

std::optional<d::TradingInput> trading_input_for(const ReconciliationOutcome& outcome,
                                                 d::ReachableTradingState state,
                                                 d::Timestamp at) noexcept
{
    using E = d::TradingEvent;
    const bool operating =
        state == d::ReachableTradingState::PAPER || state == d::ReachableTradingState::SHADOW;
    if (outcome.has_value()) {
        if (outcome.result().status() == d::ReconciliationStatus::MATCH) {
            if (state == d::ReachableTradingState::RECONCILING) {
                return d::TradingInput::signal(E::RECONCILIATION_MATCH, at);
            }
            return std::nullopt;
        }
        if (operating) {
            return d::TradingInput::trigger(d::FailClosedCause::RECONCILIATION_MISMATCH, at);
        }
        return d::TradingInput::signal(E::RECONCILIATION_MISMATCH, at);
    }
    if (operating) {
        switch (outcome.error()) {
        case Error::EXTERNAL_UNAVAILABLE:
            return d::TradingInput::trigger(d::FailClosedCause::EXECUTION_DISCONNECT, at);
        case Error::CLOCK_REGRESSION:
            return d::TradingInput::trigger(d::FailClosedCause::TIME_UNRELIABLE, at);
        case Error::VIEW_INVALID:
        case Error::VIEW_FROM_FUTURE:
        case Error::VIEW_STALE:
        case Error::ENGINE_FAILED:
        case Error::IDENTITY_EXHAUSTED:
        case Error::RESOURCE_EXHAUSTED:
            break;
        }
        return d::TradingInput::trigger(d::FailClosedCause::RECONCILIATION_MISMATCH, at);
    }
    return d::TradingInput::signal(E::RECONCILIATION_UNAVAILABLE, at);
}

// ---------------------------------------------------------------------------
// Resolution of unresolved orders
// ---------------------------------------------------------------------------

std::uint32_t unresolved_order_count(std::span<const OrderRecord> orders) noexcept
{
    std::uint32_t count = 0;
    for (const OrderRecord& r : orders) {
        if (is_unresolved(r.state) && count < std::numeric_limits<std::uint32_t>::max()) {
            ++count;
        }
    }
    return count;
}

std::optional<d::OrderInput> resolution_input(const OrderRecord& internal,
                                              const OrderRecord& external, d::Timestamp at) noexcept
{
    if (internal.client_order_id != external.client_order_id || !same_terms(internal, external) ||
        !d::is_resolution_target(external.state) || external.filled.is_negative() ||
        external.ordered < external.filled) {
        return std::nullopt;
    }
    using E = d::OrderTransitionEvent;
    if (internal.state == d::OrderState::RECONCILIATION_REQUIRED) {
        return d::OrderInput::resolution(external.state, external.filled, at);
    }
    if (internal.state != d::OrderState::SUBMITTED_UNKNOWN) {
        return std::nullopt;
    }
    switch (external.state) {
    case d::OrderState::ACKNOWLEDGED:
        return d::OrderInput::query_result(E::QUERY_FOUND_WORKING, external.filled, at);
    case d::OrderState::PARTIALLY_FILLED:
        return d::OrderInput::query_result(E::QUERY_FOUND_PARTIALLY_FILLED, external.filled, at);
    case d::OrderState::FILLED:
        return d::OrderInput::query_result(E::QUERY_FOUND_FILLED, external.filled, at);
    case d::OrderState::REJECTED:
        return d::OrderInput::query_result(E::QUERY_FOUND_REJECTED, external.filled, at);
    case d::OrderState::CANCELLED:
    case d::OrderState::EXPIRED:
    case d::OrderState::INTENT_RECEIVED:
    case d::OrderState::RMS_REJECTED:
    case d::OrderState::RISK_APPROVED:
    case d::OrderState::SUBMISSION_PENDING:
    case d::OrderState::SUBMITTED_UNKNOWN:
    case d::OrderState::CANCEL_REQUESTED:
    case d::OrderState::CANCEL_PENDING:
    case d::OrderState::RECONCILIATION_REQUIRED:
        break;
    }
    return std::nullopt;
}

std::vector<OrderResolution> plan_resolutions(const StateView& internal, const StateView& external,
                                              d::Timestamp at)
{
    std::map<std::uint64_t, std::size_t> internal_count;
    for (const OrderRecord& r : internal.orders) {
        ++internal_count[r.client_order_id.value()];
    }
    std::map<std::uint64_t, std::pair<const OrderRecord*, std::size_t>> by_id;
    for (const OrderRecord& r : external.orders) {
        auto& entry = by_id[r.client_order_id.value()];
        entry.first = &r;
        ++entry.second;
    }
    std::vector<OrderResolution> plan;
    for (const OrderRecord& r : internal.orders) {
        const auto found = by_id.find(r.client_order_id.value());
        if (found == by_id.end() || found->second.second != 1u ||
            internal_count[r.client_order_id.value()] != 1u) {
            continue;
        }
        if (const auto input = resolution_input(r, *found->second.first, at)) {
            plan.push_back(OrderResolution{r.client_order_id, *input});
        }
    }
    return plan;
}

// ---------------------------------------------------------------------------
// Canonical encoding and digest
// ---------------------------------------------------------------------------

std::optional<std::vector<std::uint8_t>>
encode_reconciliation_result(const d::ReconciliationResult& result)
{
    const auto& details = result.details();
    if (details.size() > std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> out;
    out.reserve(62 + 25 * details.size());
    put_u8(out, reconciliation_result_encoding_version);
    put_u64(out, result.header().id().value());
    put_u64(out, result.header().producer().value());
    put_u64(out, result.header().sequence().value());
    put_i64(out, result.header().produced_at().nanoseconds_since_epoch());
    put_u8(out, static_cast<std::uint8_t>(result.status()));
    put_u64(out, result.internal_source().value());
    put_u64(out, result.external_source().value());
    put_i64(out, result.as_of().nanoseconds_since_epoch());
    put_u32(out, static_cast<std::uint32_t>(details.size()));
    for (const d::Discrepancy& x : details) {
        put_u64(out, x.instrument.value());
        put_u8(out, static_cast<std::uint8_t>(x.kind));
        put_i64(out, x.internal_quantity.value());
        put_i64(out, x.external_quantity.value());
    }
    return out;
}

std::optional<d::Sha256Digest> reconciliation_result_digest(const d::ReconciliationResult& result)
{
    const auto bytes = encode_reconciliation_result(result);
    if (!bytes) {
        return std::nullopt;
    }
    audit::Sha256 hasher;
    hasher.update(std::span<const std::uint8_t>{*bytes});
    return hasher.finish();
}

}  // namespace trading_platform::reconciliation
