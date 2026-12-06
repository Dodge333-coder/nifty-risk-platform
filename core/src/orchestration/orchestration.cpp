// Production orchestration engine (TPLAT-053). See
// include/trading_platform/orchestration/orchestration.hpp for the rules.

#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/orchestration/orchestration.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::orchestration {

namespace {

namespace d = trading_platform::domain;
using E = d::OrderTransitionEvent;
using S = d::OrderState;

// SUBMITTED_UNKNOWN or RECONCILIATION_REQUIRED (order-state-machine.md
// section 4.1, U1).
bool is_unresolved(S s) noexcept
{
    return s == S::SUBMITTED_UNKNOWN || s == S::RECONCILIATION_REQUIRED;
}

// The venue holds the order and it can still trade or be cancelled.
bool is_working(S s) noexcept
{
    return s == S::ACKNOWLEDGED || s == S::PARTIALLY_FILLED || s == S::CANCEL_REQUESTED ||
           s == S::CANCEL_PENDING;
}

bool is_authoritative(E e) noexcept
{
    switch (e) {
    case E::QUERY_FOUND_WORKING:
    case E::QUERY_FOUND_PARTIALLY_FILLED:
    case E::QUERY_FOUND_FILLED:
    case E::QUERY_FOUND_REJECTED:
    case E::QUERY_NOT_FOUND:
    case E::QUERY_UNAVAILABLE:
    case E::RECONCILIATION_RESOLVED:
        return true;
    case E::RMS_REJECT:
    case E::RMS_APPROVE:
    case E::SEND_ACCEPTED:
    case E::APPROVAL_EXPIRED:
    case E::ACK:
    case E::VENUE_REJECT:
    case E::SEND_OUTCOME_UNKNOWN:
    case E::PARTIAL_FILL:
    case E::FULL_FILL:
    case E::CANCEL_CONFIRMED:
    case E::EXPIRY:
    case E::CANCEL_APPROVED:
    case E::CANCEL_SENT:
    case E::CANCEL_REJECTED_FILLED:
    case E::CANCEL_TIMEOUT:
    case E::DISCONNECT:
    case E::RESTART:
    case E::SEND_BLOCKED:
        return false;
    }
    return false;
}

bool trading_live(const d::TradingStateMachine& trading) noexcept
{
    const d::ReachableTradingState s = trading.reachable_state();
    return s == d::ReachableTradingState::PAPER || s == d::ReachableTradingState::SHADOW;
}

// True once at least `window` has passed since `since`.
bool elapsed(const std::optional<d::Timestamp>& since, d::Timestamp now,
             d::Duration window) noexcept
{
    if (!since) {
        return false;
    }
    const auto waited = now.checked_since(*since);
    return waited.has_value() && !(*waited < window);
}

// The state machine input for a venue event (order-state-machine.md
// section 2). A cancel rejection is read as "rejected, already filled";
// SEND_UNKNOWN is the venue's own "outcome unknown". nullopt for an undefined
// event type.
std::optional<d::OrderInput> to_input(const d::OrderEvent& e, d::Timestamp now) noexcept
{
    switch (e.type()) {
    case d::OrderEventType::ACK:
        return d::OrderInput::signal(E::ACK, now);
    case d::OrderEventType::REJECT:
        return d::OrderInput::signal(E::VENUE_REJECT, now);
    case d::OrderEventType::PARTIAL_FILL:
        return d::OrderInput::fill(E::PARTIAL_FILL, e.fill_quantity(), now);
    case d::OrderEventType::FULL_FILL:
        return d::OrderInput::fill(E::FULL_FILL, e.fill_quantity(), now);
    case d::OrderEventType::CANCEL_CONFIRMED:
        return d::OrderInput::signal(E::CANCEL_CONFIRMED, now);
    case d::OrderEventType::CANCEL_REJECTED:
        return d::OrderInput::signal(E::CANCEL_REJECTED_FILLED, now);
    case d::OrderEventType::EXPIRY:
        return d::OrderInput::signal(E::EXPIRY, now);
    case d::OrderEventType::SEND_UNKNOWN:
        return d::OrderInput::signal(E::SEND_OUTCOME_UNKNOWN, now);
    }
    return std::nullopt;
}

// A fill that must not be applied (no identifier, no room to remember it, or
// a seen identifier with other terms): the fill event without its quantity.
// The state machine rejects it as MALFORMED_INPUT and moves the order to
// RECONCILIATION_REQUIRED; nothing is applied (ADR-0003 D2, D3, Addendum 2).
d::OrderInput unusable_fill(const d::OrderEvent& e, d::Timestamp now) noexcept
{
    const E event = e.type() == d::OrderEventType::FULL_FILL ? E::FULL_FILL : E::PARTIAL_FILL;
    return d::OrderInput{event, now, std::nullopt, std::nullopt, std::nullopt};
}

// One expected DUPLICATE_SUPPRESSED record (all but its time).
struct ExpectedSuppression {
    d::OrderId client_order_id;
    d::VenueFillId venue_fill_id;
    d::ContractHeader event_header;
    d::OrderEventType event_type;
};

bool matches(const ExpectedSuppression& want, const audit::DuplicateSuppressedRecord& got) noexcept
{
    return want.client_order_id == got.client_order_id && want.venue_fill_id == got.venue_fill_id &&
           want.event_header == got.event_header && want.event_type == got.event_type;
}

}  // namespace

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

d::Sha256Digest config_checksum(const OrchestrationConfig& config) noexcept
{
    // At most 1 + 1 + 64 + 40 + 8 bytes: built in a fixed buffer.
    std::array<std::uint8_t, 128> buffer{};
    std::size_t size = 0;
    const auto push = [&](std::uint8_t byte) noexcept { buffer[size++] = byte; };
    const auto push_u64 = [&](std::uint64_t v) noexcept {
        for (unsigned shift = 0; shift < 64u; shift += 8u) {
            push(static_cast<std::uint8_t>(v >> shift));
        }
    };
    const auto push_u32 = [&](std::uint32_t v) noexcept {
        for (unsigned shift = 0; shift < 32u; shift += 8u) {
            push(static_cast<std::uint8_t>(v >> shift));
        }
    };
    push(orchestration_config_format_version);
    const std::string_view version = config.version.view();
    push(static_cast<std::uint8_t>(version.size()));
    for (const char c : version) {
        push(static_cast<std::uint8_t>(c));
    }
    for (const d::Duration v :
         {config.send_ack_window, config.cancel_ack_window, config.query_answer_max_age,
          config.not_found_window, config.query_retry_backoff}) {
        push_u64(static_cast<std::uint64_t>(v.nanoseconds()));
    }
    push_u32(config.max_query_attempts);
    push_u32(config.max_fill_ids_per_order);
    const auto digest = audit::sha256(std::span<const std::uint8_t>{buffer.data(), size});
    return digest ? *digest : d::Sha256Digest::zero();
}

std::optional<ConfigError> check_config(const OrchestrationConfig& config,
                                        const d::ConfigRecord& approved) noexcept
{
    for (const d::Duration v :
         {config.send_ack_window, config.cancel_ack_window, config.query_answer_max_age,
          config.not_found_window, config.query_retry_backoff}) {
        if (v.nanoseconds() <= 0) {
            return ConfigError::NON_POSITIVE_WINDOW;
        }
    }
    if (config.max_query_attempts == 0u) {
        return ConfigError::ZERO_ATTEMPTS;
    }
    if (config.max_fill_ids_per_order == 0u) {
        return ConfigError::ZERO_CAPACITY;
    }
    if (!(approved.version == config.version)) {
        return ConfigError::VERSION_MISMATCH;
    }
    if (!(approved.checksum == config_checksum(config))) {
        return ConfigError::CHECKSUM_MISMATCH;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// FillDeduplicator
// ---------------------------------------------------------------------------

std::optional<FillDeduplicator> FillDeduplicator::create(std::uint32_t capacity) noexcept
{
    if (capacity == 0u) {
        return std::nullopt;
    }
    return FillDeduplicator{capacity};
}

FillDisposition FillDeduplicator::admit(const d::OrderEvent& event) noexcept
{
    if (!d::is_fill(event.type())) {
        return FillDisposition::NOT_A_FILL;
    }
    const auto& id = event.venue_fill_id();
    if (!id) {
        return FillDisposition::MISSING_ID;
    }
    const SeenFill fill{*id, event.type(), event.fill_quantity(), event.fill_price()};
    try {
        std::vector<SeenFill>& seen = seen_[event.client_order_id().value()];
        const auto it = std::find_if(seen.begin(), seen.end(),
                                     [&](const SeenFill& s) noexcept { return s.id == *id; });
        if (it != seen.end()) {
            return *it == fill ? FillDisposition::DUPLICATE : FillDisposition::CONFLICT;
        }
        if (seen.size() >= capacity_) {
            return FillDisposition::CAPACITY_EXCEEDED;
        }
        seen.push_back(fill);
        return FillDisposition::APPLY;
    } catch (...) {
        return FillDisposition::RESOURCE_EXHAUSTED;
    }
}

std::size_t FillDeduplicator::seen_count(d::OrderId client_order_id) const noexcept
{
    const auto it = seen_.find(client_order_id.value());
    return it == seen_.end() ? 0u : it->second.size();
}

bool FillDeduplicator::has_seen(d::OrderId client_order_id, const d::VenueFillId& id) const noexcept
{
    const auto it = seen_.find(client_order_id.value());
    return it != seen_.end() && std::any_of(it->second.begin(), it->second.end(),
                                            [&](const SeenFill& s) noexcept { return s.id == id; });
}

// ---------------------------------------------------------------------------
// Rebuild
// ---------------------------------------------------------------------------

RebuildResult rebuild_from_journal(std::span<const audit::JournalRecord> records,
                                   d::ProducerId producer, std::uint32_t fill_id_capacity) noexcept
{
    try {
        auto dedup = FillDeduplicator::create(fill_id_capacity);
        if (!dedup) {
            return RebuildFailure{RebuildError::INVALID_CAPACITY, 0};
        }
        std::map<std::uint64_t, d::OrderTerms> terms;
        std::map<std::uint64_t, d::OrderStateMachine> orders;
        std::vector<ExpectedSuppression> expected;
        std::size_t matched = 0;
        std::uint64_t order_events = 0;
        std::uint64_t transitions = 0;

        for (const audit::JournalRecord& rec : records) {
            const std::uint64_t seq = rec.sequence.value();
            const RebuildFailure malformed{RebuildError::MALFORMED_RECORD, seq};
            if (rec.type == d::AuditEventType::RISK_DECISION) {
                const auto decision = audit::decode_risk_decision(rec.payload);
                if (!decision.has_value()) {
                    return malformed;
                }
                const audit::RiskDecisionRecord& r = decision.value();
                if (r.type != d::RiskDecisionType::APPROVED || !r.client_order_id) {
                    continue;
                }
                const auto order_terms =
                    d::OrderTerms::create(r.instrument, r.strategy, r.side, r.quantity,
                                          r.order_type, r.limit_price, r.time_in_force);
                if (!order_terms.has_value()) {
                    return malformed;
                }
                if (!terms.emplace(r.client_order_id->value(), order_terms.value()).second) {
                    return RebuildFailure{RebuildError::CONFLICTING_TERMS, seq};
                }
                continue;
            }
            if (rec.producer != producer) {
                continue;
            }
            switch (rec.type) {
            case d::AuditEventType::ORDER_STATE_TRANSITION:
            case d::AuditEventType::INVALID_TRANSITION: {
                const auto decoded = audit::decode_order_transition(rec.payload);
                if (!decoded.has_value() ||
                    audit::order_transition_type(decoded.value()) != rec.type) {
                    return malformed;
                }
                const d::OrderTransition& t = decoded.value();
                const std::uint64_t id = t.client_order_id.value();
                auto it = orders.find(id);
                if (it == orders.end()) {
                    const auto found = terms.find(id);
                    if (found == terms.end()) {
                        return RebuildFailure{RebuildError::MISSING_TERMS, seq};
                    }
                    auto machine =
                        d::OrderStateMachine::create(t.client_order_id, found->second, t.input.at);
                    if (!machine.has_value()) {
                        return malformed;
                    }
                    it = orders.emplace(id, machine.value()).first;
                }
                const d::OrderTransition again = it->second.apply(t.input);
                if (!(again == t)) {
                    return RebuildFailure{RebuildError::TRANSITION_MISMATCH, seq};
                }
                ++transitions;
                break;
            }
            case d::AuditEventType::ORDER_EVENT: {
                const auto event = audit::decode_order_event_record(rec.payload);
                if (!event.has_value()) {
                    return malformed;
                }
                ++order_events;
                const d::OrderEvent& e = event.value();
                if (!orders.contains(e.client_order_id().value())) {
                    break;  // The engine applies no decision to an order it does not hold.
                }
                const FillDisposition disposition = dedup->admit(e);
                if (disposition == FillDisposition::RESOURCE_EXHAUSTED) {
                    return RebuildFailure{RebuildError::RESOURCE_EXHAUSTED, seq};
                }
                if (disposition == FillDisposition::DUPLICATE) {
                    expected.push_back(ExpectedSuppression{e.client_order_id(), *e.venue_fill_id(),
                                                           e.header(), e.type()});
                }
                break;
            }
            case d::AuditEventType::DUPLICATE_SUPPRESSED: {
                const auto record = audit::decode_duplicate_suppressed(rec.payload);
                if (!record.has_value()) {
                    return malformed;
                }
                if (matched >= expected.size() || !matches(expected[matched], record.value())) {
                    return RebuildFailure{RebuildError::SUPPRESSION_MISMATCH, seq};
                }
                ++matched;
                break;
            }
            default:
                break;
            }
        }
        if (matched != expected.size()) {
            return RebuildFailure{RebuildError::SUPPRESSION_MISMATCH, 0};
        }
        return RebuiltState{std::move(orders), std::move(*dedup), order_events,
                            static_cast<std::uint64_t>(matched), transitions};
    } catch (...) {
        return RebuildFailure{RebuildError::RESOURCE_EXHAUSTED, 0};
    }
}

// ---------------------------------------------------------------------------
// Execution circuit breaker (TPLAT-079)
// ---------------------------------------------------------------------------

std::optional<ExecutionCircuitBreaker>
ExecutionCircuitBreaker::create(const CircuitBreakerConfig& config, const d::Clock& clock) noexcept
{
    if (config.failure_threshold == 0 || config.min_open_duration.is_negative()) {
        return std::nullopt;
    }
    return ExecutionCircuitBreaker{config, clock};
}

bool ExecutionCircuitBreaker::record_fault(BreakerFault fault, d::Timestamp at,
                                           std::optional<execution::ExecutionError> error) noexcept
{
    if (faults_ < std::numeric_limits<std::uint64_t>::max()) {
        ++faults_;
    }
    if (consecutive_ < std::numeric_limits<std::uint32_t>::max()) {
        ++consecutive_;
    }
    if (state_ == BreakerState::OPEN || consecutive_ < config_.failure_threshold) {
        return false;
    }
    state_ = BreakerState::OPEN;
    if (trips_ < std::numeric_limits<std::uint64_t>::max()) {
        ++trips_;
    }
    last_trip_ = BreakerTrip{fault, error, at, consecutive_};
    return true;
}

void ExecutionCircuitBreaker::record_success() noexcept
{
    if (state_ == BreakerState::CLOSED) {
        consecutive_ = 0;
    }
}

std::optional<BreakerError>
ExecutionCircuitBreaker::reset(const kill_switch::OperatorAuthority& authority) noexcept
{
    if (state_ != BreakerState::OPEN || !last_trip_) {
        return BreakerError::NOT_OPEN;
    }
    const d::Timestamp now = clock_->now();
    const auto open_for = now.checked_since(last_trip_->at);
    if (!open_for || open_for->is_negative()) {
        return BreakerError::CLOCK_UNRELIABLE;
    }
    if (*open_for < config_.min_open_duration) {
        return BreakerError::COOL_OFF_ACTIVE;
    }
    state_ = BreakerState::CLOSED;
    consecutive_ = 0;
    if (resets_ < std::numeric_limits<std::uint64_t>::max()) {
        ++resets_;
    }
    last_reset_by_ = authority.operator_id();
    last_reset_at_ = now;
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Venue rate limiter (TPLAT-081)
// ---------------------------------------------------------------------------

std::optional<VenueRateLimiter> VenueRateLimiter::create(const RateLimitConfig& config) noexcept
{
    // A zero max_order_calls fails the headroom check (the headroom is not
    // below it).
    const d::Duration zero{0};
    if (!(zero < config.window) || !(zero < config.cancel_retry_backoff) ||
        config.max_queries == 0 || config.session_cancel_budget == 0 ||
        config.cancel_headroom >= config.max_order_calls) {
        return std::nullopt;
    }
    try {
        Window orders;
        orders.times.assign(config.max_order_calls, d::Timestamp{0});
        Window queries;
        queries.times.assign(config.max_queries, d::Timestamp{0});
        return VenueRateLimiter{config, std::move(orders), std::move(queries)};
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<ThrottleReason> VenueRateLimiter::check_send(d::Timestamp now) const noexcept
{
    if (cancel_budget_exhausted()) {
        return ThrottleReason::CANCEL_BUDGET;
    }
    const std::uint64_t used = std::uint64_t{order_calls_in_window(now)} + config_.cancel_headroom;
    if (used >= config_.max_order_calls) {
        return ThrottleReason::ORDER_RATE;
    }
    return std::nullopt;
}

bool VenueRateLimiter::order_window_full(d::Timestamp now) const noexcept
{
    return order_calls_in_window(now) >= config_.max_order_calls;
}

void VenueRateLimiter::record_order_calls(d::Timestamp at, std::uint32_t calls) noexcept
{
    // Only the newest max_order_calls times are kept.
    const std::uint32_t kept = std::min(calls, config_.max_order_calls);
    for (std::uint32_t i = 0; i < kept; ++i) {
        record(orders_, at);
    }
    const std::uint64_t room = std::numeric_limits<std::uint64_t>::max() - order_calls_;
    order_calls_ += std::min<std::uint64_t>(calls, room);
}

void VenueRateLimiter::record_cancels_taken(std::uint32_t cancels) noexcept
{
    const std::uint64_t room = std::numeric_limits<std::uint64_t>::max() - cancels_taken_;
    cancels_taken_ += std::min<std::uint64_t>(cancels, room);
}

bool VenueRateLimiter::try_query(d::Timestamp now) noexcept
{
    if (queries_in_window(now) >= config_.max_queries) {
        return false;
    }
    record(queries_window_, now);
    if (queries_ < std::numeric_limits<std::uint64_t>::max()) {
        ++queries_;
    }
    return true;
}

std::uint32_t VenueRateLimiter::order_calls_in_window(d::Timestamp now) const noexcept
{
    return in_window(orders_, now);
}

std::uint32_t VenueRateLimiter::queries_in_window(d::Timestamp now) const noexcept
{
    return in_window(queries_window_, now);
}

std::uint32_t VenueRateLimiter::in_window(const Window& w, d::Timestamp now) const noexcept
{
    std::uint32_t n = 0;
    for (std::size_t i = 0; i < w.size; ++i) {
        const auto age = now.checked_since(w.times[i]);
        // Expired only once a computable, non-negative age reaches the window.
        const bool expired = age.has_value() && !age->is_negative() && !(*age < config_.window);
        n += expired ? 0u : 1u;
    }
    return n;
}

void VenueRateLimiter::record(Window& w, d::Timestamp at) noexcept
{
    const std::size_t capacity = w.times.size();
    if (w.size > 0) {
        // Never earlier than the newest call: the ring stays in time order.
        const d::Timestamp newest = w.times[(w.next + capacity - 1) % capacity];
        at = std::max(at, newest);
    }
    w.times[w.next] = at;
    w.next = (w.next + 1) % capacity;
    w.size = std::min(w.size + 1, capacity);
}

// ---------------------------------------------------------------------------
// OrchestrationEngine: creation
// ---------------------------------------------------------------------------

// Applies the cancel summary of the engine's own activation when a public
// call returns, so that it never runs inside an order loop.
class OrchestrationEngine::Settle {
  public:
    explicit Settle(OrchestrationEngine& engine) noexcept : engine_{&engine} {}
    Settle(const Settle&) = delete;
    Settle& operator=(const Settle&) = delete;
    ~Settle() { engine_->settle(); }

  private:
    OrchestrationEngine* engine_;
};

OrchestrationEngine::OrchestrationEngine(const OrchestrationConfig& config,
                                         audit::JournalWriter& journal,
                                         execution::ExecutionPort& port, OrderQueryPort& query_port,
                                         kill_switch::KillSwitchController& kill_switch,
                                         d::TradingStateMachine& trading, const d::Clock& clock,
                                         d::ProducerId producer, FillDeduplicator dedup,
                                         ExecutionCircuitBreaker* breaker,
                                         VenueRateLimiter* limiter) noexcept
    : config_{config}, journal_{&journal}, port_{&port}, query_port_{&query_port},
      kill_switch_{&kill_switch}, trading_{&trading}, clock_{&clock}, producer_{producer},
      breaker_{breaker}, limiter_{limiter}, dedup_{std::move(dedup)}
{
}

std::optional<OrchestrationEngine> OrchestrationEngine::create(
    const OrchestrationConfig& config, const d::ConfigRecord& approved,
    audit::JournalWriter& journal, execution::ExecutionPort& port, OrderQueryPort& query_port,
    kill_switch::KillSwitchController& kill_switch, d::TradingStateMachine& trading,
    const d::Clock& clock, d::ProducerId producer, ExecutionCircuitBreaker* breaker,
    VenueRateLimiter* limiter) noexcept
{
    if (check_config(config, approved).has_value() || !producer.is_valid()) {
        return std::nullopt;
    }
    auto dedup = FillDeduplicator::create(config.max_fill_ids_per_order);
    if (!dedup) {
        return std::nullopt;
    }
    return OrchestrationEngine{config,  journal, port,     query_port,        kill_switch,
                               trading, clock,   producer, std::move(*dedup), breaker,
                               limiter};
}

std::optional<OrchestrationEngine> OrchestrationEngine::restore(
    const OrchestrationConfig& config, const d::ConfigRecord& approved,
    audit::JournalWriter& journal, execution::ExecutionPort& port, OrderQueryPort& query_port,
    kill_switch::KillSwitchController& kill_switch, d::TradingStateMachine& trading,
    const d::Clock& clock, d::ProducerId producer, RebuiltState rebuilt,
    ExecutionCircuitBreaker* breaker, VenueRateLimiter* limiter) noexcept
{
    if (rebuilt.deduplicator.capacity() != config.max_fill_ids_per_order) {
        return std::nullopt;
    }
    auto engine = create(config, approved, journal, port, query_port, kill_switch, trading, clock,
                         producer, breaker, limiter);
    if (!engine) {
        return std::nullopt;
    }
    try {
        engine->dedup_ = std::move(rebuilt.deduplicator);
        for (auto& [id, machine] : rebuilt.orders) {
            engine->orders_.emplace(id, TrackedOrder{std::move(machine)});
        }
    } catch (...) {
        return std::nullopt;
    }
    // Restoring is not an adapter fault: the breaker is not told.
    engine->connection_event(E::RESTART, d::FailClosedCause::ORDER_STATE_UNKNOWN, std::nullopt);
    engine->settle();
    return engine;
}

// ---------------------------------------------------------------------------
// OrchestrationEngine: calls
// ---------------------------------------------------------------------------

SendRequestResult OrchestrationEngine::send_request(const d::ExecutionRequest& request) noexcept
{
    const Settle settle{*this};
    const auto now = read_clock();
    if (!now || !available()) {
        return SendRequestResult{SendRequestStatus::ENGINE_UNAVAILABLE, std::nullopt};
    }
    const std::uint64_t id = request.client_order_id().value();
    if (orders_.contains(id)) {
        return SendRequestResult{SendRequestStatus::DUPLICATE_ORDER, std::nullopt};
    }
    if (breaker_ != nullptr && !breaker_->allows_send()) {
        // Open breaker (TPLAT-079): no order is created and nothing reaches
        // the gate.
        ++counters_.breaker_refusals;
        return SendRequestResult{SendRequestStatus::CIRCUIT_OPEN, std::nullopt};
    }
    if (limiter_ != nullptr) {
        // Rate limit and cancel budget (TPLAT-081): refused like CIRCUIT_OPEN,
        // before the order is created; the engine is not halted.
        if (const auto throttle = limiter_->check_send(*now)) {
            if (*throttle == ThrottleReason::CANCEL_BUDGET) {
                ++counters_.cancel_budget_refusals;
                return SendRequestResult{SendRequestStatus::CANCEL_BUDGET_EXHAUSTED, std::nullopt};
            }
            ++counters_.rate_limited_sends;
            return SendRequestResult{SendRequestStatus::RATE_LIMITED, std::nullopt};
        }
    }
    auto machine = d::OrderStateMachine::create(request.client_order_id(), request.terms(), *now);
    if (!machine.has_value()) {
        return SendRequestResult{SendRequestStatus::ENGINE_UNAVAILABLE, std::nullopt};
    }
    TrackedOrder* order = nullptr;
    try {
        order = &orders_.emplace(id, TrackedOrder{machine.value()}).first->second;
    } catch (...) {
        note_internal_failure(*now);
        return SendRequestResult{SendRequestStatus::ENGINE_UNAVAILABLE, std::nullopt};
    }
    TrackedOrder& o = *order;
    (void)apply(id, o, d::OrderInput::signal(E::RMS_APPROVE, *now), *now);
    o.expires_at = request.expires_at();
    if (!available()) {
        // The approval could not be journaled: nothing is sent. The order
        // stays RISK_APPROVED until its expiry.
        ++counters_.requests_not_sent;
        return SendRequestResult{SendRequestStatus::NOT_SENT, std::nullopt};
    }

    const kill_switch::SendResult gate = kill_switch_->send(request);
    if (gate.status == kill_switch::SendStatus::SENT ||
        gate.status == kill_switch::SendStatus::PORT_REFUSED) {
        count_order_calls(*now, 1, 0);  // The port was called.
    }
    switch (gate.status) {
    case kill_switch::SendStatus::SENT:
        o.registered = true;
        o.in_flight = true;
        o.sent_at = *now;
        o.expires_at.reset();
        ++counters_.requests_sent;
        breaker_success();
        (void)apply(id, o, d::OrderInput::signal(E::SEND_ACCEPTED, *now), *now);
        return SendRequestResult{SendRequestStatus::SENT, gate};
    case kill_switch::SendStatus::BLOCKED:
        if (gate.journal_failure) {
            note_journal_failure(*gate.journal_failure, *now);
        }
        o.expires_at.reset();
        ++counters_.requests_blocked;
        (void)apply(id, o, d::OrderInput::signal(E::SEND_BLOCKED, *now), *now);
        return SendRequestResult{SendRequestStatus::BLOCKED, gate};
    case kill_switch::SendStatus::PORT_REFUSED:
        if (gate.port_error == execution::ExecutionError::REQUEST_EXPIRED) {
            o.expires_at.reset();
            ++counters_.approvals_expired;
            (void)apply(id, o, d::OrderInput::signal(E::APPROVAL_EXPIRED, *now), *now);
            return SendRequestResult{SendRequestStatus::APPROVAL_EXPIRED, gate};
        }
        if (gate.port_error) {
            breaker_fault(BreakerFault::PORT_ERROR, *now, gate.port_error);
        }
        break;
    case kill_switch::SendStatus::NOT_REGISTERED:
        break;
    }
    ++counters_.requests_not_sent;
    return SendRequestResult{SendRequestStatus::NOT_SENT, gate};
}

std::optional<execution::ExecutionError> OrchestrationEngine::poll() noexcept
{
    const Settle settle{*this};
    const auto now = read_clock();
    if (!now) {
        return execution::ExecutionError::CLOCK_REGRESSION;
    }
    std::optional<execution::ExecutionError> port_error;
    const execution::EventBatch batch = port_->advance_to(*now);
    if (!batch.has_value()) {
        port_error = batch.error();
        ++counters_.port_errors;
        breaker_fault(BreakerFault::PORT_ERROR, *now, port_error);
    } else {
        if (!batch.events().empty()) {
            breaker_success();
        }
        for (const d::OrderEvent& event : batch.events()) {
            process_event(event, *now);
        }
    }
    apply_timeouts(*now);
    run_queries(*now);
    retry_kill_switch_cancels(*now);
    return port_error;
}

std::optional<OrderCallError> OrchestrationEngine::request_cancel(d::OrderId id) noexcept
{
    const Settle settle{*this};
    const auto now = read_clock();
    if (!now) {
        return OrderCallError::ENGINE_UNAVAILABLE;
    }
    const auto it = orders_.find(id.value());
    if (it == orders_.end()) {
        return OrderCallError::UNKNOWN_ORDER;
    }
    TrackedOrder& o = it->second;
    const S s = o.machine.state();
    if (s == S::ACKNOWLEDGED || s == S::PARTIALLY_FILLED) {
        (void)apply(id.value(), o, d::OrderInput::signal(E::CANCEL_APPROVED, *now), *now);
    }
    if (o.machine.state() != S::CANCEL_REQUESTED) {
        return OrderCallError::NOT_CANCELLABLE;
    }
    const auto refused = port_->request_cancel(id);
    count_order_calls(*now, 1, refused ? 0 : 1);
    if (refused) {
        ++counters_.cancels_refused;
        breaker_fault(BreakerFault::PORT_ERROR, *now, refused);
        return OrderCallError::PORT_REFUSED;
    }
    breaker_success();
    ++counters_.cancels_sent;
    o.cancel_sent_at = *now;
    (void)apply(id.value(), o, d::OrderInput::signal(E::CANCEL_SENT, *now), *now);
    return std::nullopt;
}

void OrchestrationEngine::apply_cancel_summary(const kill_switch::CancelSummary& summary) noexcept
{
    const Settle settle{*this};
    const auto now = read_clock();
    if (!now) {
        return;
    }
    apply_cancels(summary, *now);
}

std::optional<kill_switch::CancelSummary>
OrchestrationEngine::request_kill_switch_cancels() noexcept
{
    const Settle settle{*this};
    const auto now = read_clock();
    if (!now) {
        return std::nullopt;
    }
    last_cancel_pass_ = *now;
    kill_switch::CancelSummary summary = kill_switch_->request_cancels();
    apply_cancels(summary, *now);
    return summary;
}

std::optional<kill_switch::ActivationReport> OrchestrationEngine::take_activation() noexcept
{
    std::optional<kill_switch::ActivationReport> taken = std::move(activation_);
    activation_.reset();
    return taken;
}

void OrchestrationEngine::on_disconnect() noexcept
{
    const Settle settle{*this};
    connection_event(E::DISCONNECT, d::FailClosedCause::EXECUTION_DISCONNECT,
                     BreakerFault::DISCONNECT);
}

void OrchestrationEngine::on_adapter_restart() noexcept
{
    const Settle settle{*this};
    connection_event(E::RESTART, d::FailClosedCause::ORDER_STATE_UNKNOWN,
                     BreakerFault::ADAPTER_RESTART);
}

std::optional<OrderCallError>
OrchestrationEngine::apply_authoritative(d::OrderId id, const d::OrderInput& input) noexcept
{
    const Settle settle{*this};
    const auto now = read_clock();
    if (!now) {
        return OrderCallError::ENGINE_UNAVAILABLE;
    }
    const auto it = orders_.find(id.value());
    if (it == orders_.end()) {
        return OrderCallError::UNKNOWN_ORDER;
    }
    if (!is_authoritative(input.event)) {
        return OrderCallError::NOT_AUTHORITATIVE;
    }
    d::OrderInput at_now = input;
    at_now.at = *now;
    (void)apply(id.value(), it->second, at_now, *now);
    return std::nullopt;
}

const d::OrderStateMachine* OrchestrationEngine::order(d::OrderId id) const noexcept
{
    const auto it = orders_.find(id.value());
    return it == orders_.end() ? nullptr : &it->second.machine;
}

std::uint32_t OrchestrationEngine::unresolved_count() const noexcept
{
    std::uint32_t n = 0;
    for (const auto& [id, o] : orders_) {
        n += is_unresolved(o.machine.state()) ? 1u : 0u;
    }
    return n;
}

std::vector<d::OrderId> OrchestrationEngine::order_ids() const noexcept
{
    try {
        std::vector<d::OrderId> ids;
        ids.reserve(orders_.size());
        for (const auto& [id, o] : orders_) {
            ids.push_back(d::OrderId{id});
        }
        return ids;
    } catch (...) {
        return {};
    }
}

// ---------------------------------------------------------------------------
// OrchestrationEngine: internals
// ---------------------------------------------------------------------------

std::optional<d::Timestamp> OrchestrationEngine::read_clock() noexcept
{
    if (clock_regressed_) {
        return std::nullopt;
    }
    const d::Timestamp now = clock_->now();
    if (last_reading_ && now < *last_reading_) {
        clock_regressed_ = true;
        fail_closed(d::FailClosedCause::TIME_UNRELIABLE, *last_reading_);
        return std::nullopt;
    }
    last_reading_ = now;
    return now;
}

void OrchestrationEngine::process_event(const d::OrderEvent& event, d::Timestamp now) noexcept
{
    ++counters_.events_received;
    const auto entry = audit::order_event_entry(event, now, producer_);
    if (!entry.has_value() && entry.failure().error == audit::JournalError::INVALID_ENTRY) {
        // An undefined event type: it can be neither journaled nor applied.
        ++counters_.malformed_events;
        fail_closed(d::FailClosedCause::ORDER_STATE_UNKNOWN, now);
        return;
    }
    journal(entry, now);

    const std::uint64_t id = event.client_order_id().value();
    const auto it = orders_.find(id);
    if (it == orders_.end()) {
        ++counters_.events_for_unknown_orders;
        fail_closed(d::FailClosedCause::ORDER_STATE_UNKNOWN, now);
        return;
    }
    TrackedOrder& o = it->second;
    o.heard = true;

    switch (dedup_.admit(event)) {
    case FillDisposition::DUPLICATE:
        ++counters_.duplicates_suppressed;
        journal(
            audit::duplicate_suppressed_entry(
                audit::DuplicateSuppressedRecord{event.client_order_id(), *event.venue_fill_id(),
                                                 event.header(), event.type(), now},
                producer_),
            now);
        return;
    case FillDisposition::MISSING_ID:
        ++counters_.fills_without_id;
        (void)apply(id, o, unusable_fill(event, now), now);
        return;
    case FillDisposition::CAPACITY_EXCEEDED:
        ++counters_.fills_over_capacity;
        (void)apply(id, o, unusable_fill(event, now), now);
        return;
    case FillDisposition::CONFLICT:
        // A seen identifier with other terms: a reused identifier is never
        // read as a redelivery (ADR-0003 Addendum 2, finding F1).
        ++counters_.fill_id_conflicts;
        (void)apply(id, o, unusable_fill(event, now), now);
        return;
    case FillDisposition::RESOURCE_EXHAUSTED:
        note_internal_failure(now);
        (void)apply(id, o, unusable_fill(event, now), now);
        return;
    case FillDisposition::NOT_A_FILL:
    case FillDisposition::APPLY:
        break;
    }
    const auto input = to_input(event, now);
    if (!input) {
        return;  // Unreachable: an undefined type cannot be journaled (above).
    }
    ++counters_.events_applied;
    (void)apply(id, o, *input, now);
}

void OrchestrationEngine::apply_timeouts(d::Timestamp now) noexcept
{
    for (auto& [id, o] : orders_) {
        const S s = o.machine.state();
        if (s == S::SUBMISSION_PENDING && !o.heard &&
            elapsed(o.sent_at, now, config_.send_ack_window)) {
            ++counters_.send_timeouts;
            (void)apply(id, o, d::OrderInput::signal(E::SEND_OUTCOME_UNKNOWN, now), now);
        } else if (s == S::CANCEL_PENDING &&
                   elapsed(o.cancel_sent_at, now, config_.cancel_ack_window)) {
            if (!o.machine.cancel_rejected_as_filled()) {
                ++counters_.cancel_timeouts;
                (void)apply(id, o, d::OrderInput::signal(E::CANCEL_TIMEOUT, now), now);
            } else if (!o.query_due) {
                // A rejected cancel and no fill (TPLAT-080; finding F3): ask
                // the venue before timing out (run_queries, at once).
                ++counters_.cancel_reject_checks;
                o.query_due = now;
                o.query_attempts = 0;
            }
        } else if (s == S::RISK_APPROVED && o.expires_at && !(now < *o.expires_at)) {
            ++counters_.approvals_expired;
            o.expires_at.reset();
            (void)apply(id, o, d::OrderInput::signal(E::APPROVAL_EXPIRED, now), now);
        }
    }
}

void OrchestrationEngine::run_queries(d::Timestamp now) noexcept
{
    for (auto& [id, o] : orders_) {
        const S s = o.machine.state();
        if ((s == S::SUBMITTED_UNKNOWN || s == S::CANCEL_PENDING) && o.query_due &&
            !(now < *o.query_due)) {
            if (limiter_ != nullptr && !limiter_->try_query(now)) {
                // Over the query limit (TPLAT-081): asked at a later poll(),
                // not an attempt.
                ++counters_.queries_deferred;
                continue;
            }
            query_one(id, o, now);
        }
    }
}

void OrchestrationEngine::query_one(std::uint64_t id, TrackedOrder& o, d::Timestamp now) noexcept
{
    ++counters_.queries;
    ++o.query_attempts;
    const OrderQueryAnswer answer = query_port_->query_order(d::OrderId{id});
    const auto age = now.checked_since(answer.as_of);
    const bool fresh =
        age.has_value() && !age->is_negative() && !(config_.query_answer_max_age < *age);
    // A rejected cancel (TPLAT-080): only "still working", described at or
    // after the cancel was sent, is usable. FILLED is not: the fill itself
    // may still arrive, and NOT_FOUND contradicts the acknowledged order.
    const bool cancel_check = o.machine.state() == S::CANCEL_PENDING;
    const bool after_cancel = o.cancel_sent_at && !(answer.as_of < *o.cancel_sent_at);

    std::optional<d::OrderInput> input;
    if (fresh && answer.status == QueryStatus::FOUND && answer.venue_state &&
        (!cancel_check || after_cancel)) {
        const auto report = [&](E e) { return d::OrderInput::query_result(e, answer.filled, now); };
        switch (*answer.venue_state) {
        case S::ACKNOWLEDGED:
            input = report(E::QUERY_FOUND_WORKING);
            break;
        case S::PARTIALLY_FILLED:
            input = report(E::QUERY_FOUND_PARTIALLY_FILLED);
            break;
        case S::FILLED:
            if (!cancel_check) {
                input = report(E::QUERY_FOUND_FILLED);
            }
            break;
        case S::REJECTED:
            if (!cancel_check) {
                input = report(E::QUERY_FOUND_REJECTED);
            }
            break;
        default:
            break;  // No QUERY_* row: not usable.
        }
    } else if (!cancel_check && fresh && answer.status == QueryStatus::NOT_FOUND &&
               elapsed(o.sent_at, now, config_.not_found_window)) {
        input = d::OrderInput::signal(E::QUERY_NOT_FOUND, now);
    }
    if (input) {
        ++counters_.query_answers_applied;
        const bool not_found = input->event == E::QUERY_NOT_FOUND;
        const d::OrderTransition t = apply(id, o, *input, now);
        if (cancel_check && t.outcome == d::TransitionOutcome::APPLIED) {
            ++counters_.cancel_rejects_resolved;
        }
        if (not_found) {
            // A visibility lag longer than not_found_window (finding F2).
            breaker_fault(BreakerFault::QUERY_NOT_FOUND, now);
        } else {
            breaker_success();
        }
        return;
    }
    ++counters_.query_answers_unusable;
    if (answer.status == QueryStatus::UNAVAILABLE) {
        breaker_fault(BreakerFault::QUERY_UNAVAILABLE, now);
    }
    const auto next = now.checked_add(config_.query_retry_backoff);
    if (o.query_attempts >= config_.max_query_attempts || !next) {
        if (cancel_check) {
            // No usable answer for the rejected cancel: the timeout it
            // replaced (RECONCILIATION_REQUIRED, fail closed).
            ++counters_.cancel_timeouts;
            (void)apply(id, o, d::OrderInput::signal(E::CANCEL_TIMEOUT, now), now);
            return;
        }
        (void)apply(id, o, d::OrderInput::signal(E::QUERY_UNAVAILABLE, now), now);
        return;
    }
    o.query_due = *next;
}

void OrchestrationEngine::connection_event(E event, d::FailClosedCause cause,
                                           std::optional<BreakerFault> fault) noexcept
{
    const auto now = read_clock();
    if (!now) {
        return;
    }
    const d::ReachableTradingState before = trading_->reachable_state();
    for (auto& [id, o] : orders_) {
        if (!d::is_terminal(o.machine.state())) {
            (void)apply(id, o, d::OrderInput::signal(event, *now), *now);
        }
    }
    if (trading_->reachable_state() == before) {
        fail_closed(cause, *now);
    }
    if (fault) {
        breaker_fault(*fault, *now);
    }
}

d::OrderTransition OrchestrationEngine::apply(std::uint64_t id, TrackedOrder& o,
                                              const d::OrderInput& input, d::Timestamp now) noexcept
{
    const bool was_unresolved = is_unresolved(o.machine.state());
    const d::OrderTransition t = o.machine.apply(input);
    ++counters_.transitions;
    if (t.outcome == d::TransitionOutcome::INVALID) {
        ++counters_.invalid_transitions;
    } else if (t.outcome == d::TransitionOutcome::LATE_FILL_ANOMALY) {
        ++counters_.late_fill_anomalies;
    }
    journal(audit::order_transition_entry(t, now, producer_), now);
    update_kill_switch(id, o, t);
    if (t.to == S::SUBMITTED_UNKNOWN) {
        if (t.from != S::SUBMITTED_UNKNOWN) {
            o.query_due = now;
            o.query_attempts = 0;
        }
    } else if (t.from != S::CANCEL_PENDING || t.to != S::CANCEL_PENDING) {
        // A race fill or a repeated rejection in CANCEL_PENDING keeps a
        // rejected cancel's query (TPLAT-080) due.
        o.query_due.reset();
    }
    if (trading_live(*trading_)) {
        if (t.outcome != d::TransitionOutcome::APPLIED) {
            fail_closed(d::FailClosedCause::INVALID_ORDER_TRANSITION, now);
        } else if (is_unresolved(t.to) && !was_unresolved) {
            fail_closed(d::FailClosedCause::ORDER_STATE_UNKNOWN, now);
        }
    }
    return t;
}

void OrchestrationEngine::update_kill_switch(std::uint64_t id, TrackedOrder& o,
                                             const d::OrderTransition& t) noexcept
{
    const d::OrderId order_id{id};
    if (d::is_terminal(t.to)) {
        if (o.registered) {
            if (kill_switch_->order_terminal(order_id).has_value()) {
                ++counters_.kill_switch_errors;
            }
            o.registered = false;
            o.in_flight = false;
        }
        return;
    }
    if (!is_working(t.to)) {
        return;
    }
    if (o.in_flight) {
        if (kill_switch_->order_acknowledged(order_id).has_value()) {
            ++counters_.kill_switch_errors;
        }
        o.in_flight = false;
    }
    if (!o.registered) {
        // Resolved to a working state by reconciliation (for example after
        // a restart): the kill switch must be able to cancel it.
        if (kill_switch_->register_working_order(order_id).has_value()) {
            ++counters_.kill_switch_errors;
        } else {
            o.registered = true;
        }
    }
    if (t.from == S::CANCEL_PENDING && t.to != S::CANCEL_PENDING) {
        // A rejected cancel found working (TPLAT-080; the only way from
        // CANCEL_PENDING to a working state): the kill switch may send its
        // cancel again.
        if (kill_switch_->cancel_rejected(order_id).has_value()) {
            ++counters_.kill_switch_errors;
        }
    }
}

void OrchestrationEngine::fail_closed(d::FailClosedCause cause, d::Timestamp now) noexcept
{
    if (!trading_live(*trading_)) {
        return;
    }
    // Through the kill switch (TPLAT-068 ruling, option (a)): it sets the
    // latch, applies the trigger at its own clock reading, journals the
    // activation and the transition, and sends the cancels.
    kill_switch::ActivationReport report = kill_switch_->activate_on_trigger(cause, *trading_);
    ++counters_.fail_closed_triggers;
    const std::optional<audit::JournalFailure> failure = report.journal_failure;
    if (report.internal_failure) {
        internal_failure_ = true;
    }
    activation_ = std::move(report);
    cancels_due_ = now;
    try {
        triggers_.push_back(cause);
    } catch (...) {
        internal_failure_ = true;
    }
    if (failure) {
        note_journal_failure(*failure, now);
    }
}

void OrchestrationEngine::breaker_fault(BreakerFault fault, d::Timestamp now,
                                        std::optional<execution::ExecutionError> error) noexcept
{
    if (breaker_ == nullptr || (error && !is_adapter_fault(*error))) {
        return;
    }
    if (breaker_->record_fault(fault, now, error)) {
        ++counters_.breaker_trips;
        // Like every engine halt, through the kill switch (nothing happens
        // unless the trading state is live; the open breaker refuses sends
        // either way).
        fail_closed(d::FailClosedCause::EXECUTION_DISCONNECT, now);
    }
}

void OrchestrationEngine::breaker_success() noexcept
{
    if (breaker_ != nullptr) {
        breaker_->record_success();
    }
}

void OrchestrationEngine::count_order_calls(d::Timestamp now, std::uint32_t calls,
                                            std::uint32_t cancels_taken) noexcept
{
    if (limiter_ == nullptr) {
        return;
    }
    limiter_->record_order_calls(now, calls);
    limiter_->record_cancels_taken(cancels_taken);
}

void OrchestrationEngine::retry_kill_switch_cancels(d::Timestamp now) noexcept
{
    if (limiter_ == nullptr || !kill_switch_->is_active() ||
        kill_switch_->cancels_sent_count() >= kill_switch_->working_order_count()) {
        return;
    }
    // The later of the activation and the previous pass.
    std::optional<d::Timestamp> since = kill_switch_->activated_at();
    if (last_cancel_pass_ && (!since || *since < *last_cancel_pass_)) {
        since = last_cancel_pass_;
    }
    if (since && !elapsed(since, now, limiter_->config().cancel_retry_backoff)) {
        return;
    }
    if (limiter_->order_window_full(now)) {
        ++counters_.cancel_retries_deferred;
        return;
    }
    ++counters_.cancel_retries;
    last_cancel_pass_ = now;
    apply_cancels(kill_switch_->request_cancels(), now);
}

void OrchestrationEngine::settle() noexcept
{
    if (!cancels_due_ || !activation_) {
        return;
    }
    const d::Timestamp at = *cancels_due_;
    cancels_due_.reset();
    // The trading state is no longer live, so nothing applied here raises
    // another activation.
    apply_cancels(activation_->cancels, at);
}

void OrchestrationEngine::apply_cancels(const kill_switch::CancelSummary& summary,
                                        d::Timestamp now) noexcept
{
    // Every cancel of the pass reached the port (TPLAT-081); `sent` counts
    // those it took, for all orders.
    const std::size_t refused = summary.failures.size() + summary.in_flight_failures.size();
    const std::size_t calls = std::min<std::size_t>(std::size_t{summary.sent} + refused,
                                                    std::numeric_limits<std::uint32_t>::max());
    count_order_calls(now, static_cast<std::uint32_t>(calls), summary.sent);
    for (const d::OrderId id : summary.sent_orders) {
        const auto it = orders_.find(id.value());
        if (it == orders_.end()) {
            continue;
        }
        TrackedOrder& o = it->second;
        const S s = o.machine.state();
        if (s == S::ACKNOWLEDGED || s == S::PARTIALLY_FILLED) {
            (void)apply(id.value(), o, d::OrderInput::signal(E::CANCEL_APPROVED, now), now);
        }
        if (o.machine.state() == S::CANCEL_REQUESTED) {
            ++counters_.cancels_sent;
            o.cancel_sent_at = now;
            (void)apply(id.value(), o, d::OrderInput::signal(E::CANCEL_SENT, now), now);
        }
    }
    const auto in_flight = [&](d::OrderId id) {
        const auto it = orders_.find(id.value());
        if (it != orders_.end() && it->second.machine.state() == S::SUBMISSION_PENDING) {
            (void)apply(id.value(), it->second, d::OrderInput::signal(E::SEND_OUTCOME_UNKNOWN, now),
                        now);
        }
    };
    for (const d::OrderId id : summary.in_flight_sent) {
        in_flight(id);
    }
    for (const kill_switch::CancelFailure& failure : summary.in_flight_failures) {
        in_flight(failure.client_order_id);
    }
}

void OrchestrationEngine::journal(const audit::JournalResult<audit::JournalEntry>& entry,
                                  d::Timestamp now) noexcept
{
    if (!entry.has_value()) {
        note_journal_failure(entry.failure(), now);
        return;
    }
    const auto appended = journal_->append(entry.value());
    if (!appended.has_value()) {
        note_journal_failure(appended.failure(), now);
    }
}

void OrchestrationEngine::note_journal_failure(const audit::JournalFailure& failure,
                                               d::Timestamp now) noexcept
{
    if (journal_failure_) {
        return;
    }
    journal_failure_ = failure;
    fail_closed(audit::fail_closed_cause(failure), now);
}

void OrchestrationEngine::note_internal_failure(d::Timestamp now) noexcept
{
    if (internal_failure_) {
        return;
    }
    internal_failure_ = true;
    fail_closed(d::FailClosedCause::ORDER_STATE_UNKNOWN, now);
}

}  // namespace trading_platform::orchestration
