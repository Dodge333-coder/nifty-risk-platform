// Pre-trade risk engine, config checksum, and the ExecutionRequest issuer
// (TPLAT-020). See include/trading_platform/rms/risk_engine.hpp for the rules.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/rms/issuer.hpp>
#include <trading_platform/rms/risk_config.hpp>
#include <trading_platform/rms/risk_engine.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace trading_platform::rms {

namespace d = domain;
using Code = d::RejectionCode;

// ---------------------------------------------------------------------------
// ExecutionRequestIssuer
// ---------------------------------------------------------------------------

d::Result<d::ExecutionRequest> ExecutionRequestIssuer::issue(d::ContractHeader header,
                                                             d::OrderId client_order_id,
                                                             const d::RiskDecision& decision,
                                                             d::KillSwitchEpoch kill_switch_epoch,
                                                             d::Timestamp now)
{
    return d::ExecutionRequest::issue(d::ExecutionIssuanceKey{}, std::move(header), client_order_id,
                                      decision, kill_switch_epoch, now);
}

namespace {

// ---------------------------------------------------------------------------
// Config checksum and validation
// ---------------------------------------------------------------------------

class Encoder {
  public:
    void u8(std::uint8_t v) { out_.push_back(v); }

    void u32(std::uint32_t v)
    {
        for (unsigned shift = 0; shift < 32u; shift += 8u) {
            out_.push_back(static_cast<std::uint8_t>(v >> shift));
        }
    }

    void u64(std::uint64_t v)
    {
        for (unsigned shift = 0; shift < 64u; shift += 8u) {
            out_.push_back(static_cast<std::uint8_t>(v >> shift));
        }
    }

    // Two's-complement bit pattern (conversion is modular in C++20).
    void i64(std::int64_t v) { u64(static_cast<std::uint64_t>(v)); }

    // False if the list is too long to encode.
    template <typename T, typename Put> bool list(const std::vector<T>& items, Put put)
    {
        if (items.size() > std::numeric_limits<std::uint32_t>::max()) {
            return false;
        }
        u32(static_cast<std::uint32_t>(items.size()));
        for (const T& item : items) {
            put(item);
        }
        return true;
    }

    const std::vector<std::uint8_t>& bytes() const noexcept { return out_; }

  private:
    std::vector<std::uint8_t> out_;
};

// Presence byte, then the value if present.
template <typename T, typename Put> void field(Encoder& e, const std::optional<T>& v, Put put)
{
    e.u8(v.has_value() ? 1 : 0);
    if (v) {
        put(*v);
    }
}

std::optional<d::Sha256Digest> checksum_of(const RiskConfig& c)
{
    Encoder e;
    bool ok = true;
    const auto u8_of = [&](auto v) { e.u8(static_cast<std::uint8_t>(v)); };
    const auto qty = [&](d::Quantity q) { e.i64(q.value()); };
    const auto money = [&](d::Money m) { e.i64(m.units()); };
    const auto duration = [&](d::Duration t) { e.i64(t.nanoseconds()); };
    const auto count = [&](std::uint32_t v) { e.u32(v); };

    // Length byte, then the characters (at most 64).
    const auto text = [&](std::string_view t) {
        e.u8(static_cast<std::uint8_t>(t.size()));
        for (const char ch : t) {
            e.u8(static_cast<std::uint8_t>(ch));
        }
    };

    field(e, c.version, [&](const d::ConfigVersion& v) { text(v.view()); });
    field(e, c.schema_version, count);
    field(e, c.mode, u8_of);
    field(e, c.effective_from, [&](d::Timestamp t) { e.i64(t.nanoseconds_since_epoch()); });
    field(e, c.change_record_id, [&](const ChangeRecordId& v) { text(v.view()); });
    field(e, c.allowed_modes, [&](const auto& list) { ok = e.list(list, u8_of) && ok; });
    field(e, c.allowed_instruments, [&](const auto& list) {
        ok = e.list(list, [&](d::InstrumentId id) { e.u64(id.value()); }) && ok;
    });
    field(e, c.allowed_strategies, [&](const auto& list) {
        ok = e.list(list, [&](d::StrategyId id) { e.u64(id.value()); }) && ok;
    });
    field(e, c.allowed_order_types, [&](const auto& list) { ok = e.list(list, u8_of) && ok; });
    field(e, c.max_market_data_age, duration);
    field(e, c.max_price_deviation_bps, count);
    field(e, c.min_order_quantity, qty);
    field(e, c.max_order_quantity, qty);
    field(e, c.lot_size, qty);
    field(e, c.max_order_notional, money);
    field(e, c.max_open_orders, count);
    field(e, c.max_orders_per_window, count);
    field(e, c.order_rate_window, duration);
    field(e, c.max_position, qty);
    field(e, c.max_gross_exposure, money);
    field(e, c.max_net_exposure, money);
    field(e, c.max_daily_loss, money);
    field(e, c.max_drawdown, money);
    field(e, c.loss_breach_policy, u8_of);
    field(e, c.min_margin_buffer, money);
    field(e, c.decision_ttl, duration);
    if (!ok) {
        return std::nullopt;
    }
    return audit::sha256(std::span<const std::uint8_t>{e.bytes()});
}

bool all_present(const RiskConfig& c) noexcept
{
    return c.version && c.checksum && c.schema_version && c.mode && c.effective_from &&
           c.change_record_id && c.allowed_modes && c.allowed_instruments && c.allowed_strategies &&
           c.allowed_order_types && c.max_market_data_age && c.max_price_deviation_bps &&
           c.min_order_quantity && c.max_order_quantity && c.lot_size && c.max_order_notional &&
           c.max_open_orders && c.max_orders_per_window && c.order_rate_window && c.max_position &&
           c.max_gross_exposure && c.max_net_exposure && c.max_daily_loss && c.max_drawdown &&
           c.loss_breach_policy && c.min_margin_buffer && c.decision_ttl;
}

// Structural bounds only; assumes all_present().
bool in_range(const RiskConfig& c) noexcept
{
    const bool modes_ok = std::all_of(
        c.allowed_modes->begin(), c.allowed_modes->end(), [](d::ReachableTradingState s) {
            return s == d::ReachableTradingState::PAPER || s == d::ReachableTradingState::SHADOW;
        });
    const bool instruments_ok =
        std::all_of(c.allowed_instruments->begin(), c.allowed_instruments->end(),
                    [](d::InstrumentId id) { return id.is_valid(); });
    const bool strategies_ok =
        std::all_of(c.allowed_strategies->begin(), c.allowed_strategies->end(),
                    [](d::StrategyId id) { return id.is_valid(); });
    const bool types_ok = std::all_of(
        c.allowed_order_types->begin(), c.allowed_order_types->end(),
        [](d::OrderType t) { return t == d::OrderType::LIMIT || t == d::OrderType::MARKET; });
    const bool policy_ok = *c.loss_breach_policy == LossBreachPolicy::HALT ||
                           *c.loss_breach_policy == LossBreachPolicy::REDUCE_ONLY;
    const bool mode_ok =
        *c.mode == d::ReachableTradingState::PAPER || *c.mode == d::ReachableTradingState::SHADOW;
    const d::Money zero = d::Money::from_units(0);
    return *c.schema_version == risk_config_schema_version && mode_ok && modes_ok &&
           instruments_ok && strategies_ok && types_ok && policy_ok &&
           !c.max_market_data_age->is_negative() && *c.max_price_deviation_bps <= 10'000u &&
           c.min_order_quantity->is_positive() && *c.max_order_quantity >= *c.min_order_quantity &&
           c.lot_size->is_positive() && *c.max_order_notional > zero && *c.max_open_orders > 0u &&
           *c.max_orders_per_window > 0u && c.order_rate_window->nanoseconds() > 0 &&
           c.max_position->is_positive() && *c.max_gross_exposure > zero &&
           *c.max_net_exposure > zero && *c.max_net_exposure <= *c.max_gross_exposure &&
           *c.max_daily_loss > zero && *c.max_drawdown > zero && *c.min_margin_buffer >= zero &&
           c.decision_ttl->nanoseconds() > 0;
}

std::optional<ConfigError> validate(const RiskConfig& c, const d::ConfigRecord& approved) noexcept
{
    if (!all_present(c)) {
        return ConfigError::MISSING_FIELD;
    }
    if (!in_range(c)) {
        return ConfigError::OUT_OF_RANGE;
    }
    std::optional<d::Sha256Digest> computed;
    try {
        computed = checksum_of(c);
    } catch (...) {
        computed.reset();
    }
    if (!computed) {
        return ConfigError::CHECKSUM_UNAVAILABLE;
    }
    if (*computed != *c.checksum) {
        return ConfigError::CHECKSUM_MISMATCH;
    }
    if (!(d::ConfigRecord{*c.version, *c.checksum} == approved)) {
        return ConfigError::NOT_APPROVED;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Checked helpers
// ---------------------------------------------------------------------------

std::optional<std::int64_t> checked_abs(std::int64_t v) noexcept
{
    return v < 0 ? d::detail::checked_negate(v) : std::optional<std::int64_t>{v};
}

// |limit - reference| <= reference * bps / 10'000, evaluated without
// division as |limit - reference| * 10'000 <= reference * bps. False on
// overflow (fail closed). Requires reference > 0.
bool within_band(d::Price limit, d::Price reference, std::uint32_t bps) noexcept
{
    const auto diff = d::detail::checked_sub(limit.units(), reference.units());
    if (!diff) {
        return false;
    }
    const auto magnitude = checked_abs(*diff);
    if (!magnitude) {
        return false;
    }
    const auto lhs = d::detail::checked_mul(*magnitude, 10'000);
    const auto rhs = d::detail::checked_mul(reference.units(), static_cast<std::int64_t>(bps));
    return lhs && rhs && *lhs <= *rhs;
}

// reference + ceil(reference * bps / 10'000): the worst price a market order
// is assumed to trade at. Requires reference > 0.
std::optional<d::Price> market_order_price(d::Price reference, std::uint32_t bps) noexcept
{
    const auto scaled = d::detail::checked_mul(reference.units(), static_cast<std::int64_t>(bps));
    if (!scaled) {
        return std::nullopt;
    }
    const std::int64_t widen = *scaled / 10'000 + (*scaled % 10'000 != 0 ? 1 : 0);
    return reference.checked_add(d::Price::from_units(widen));
}

bool is_operating_mode(d::ReachableTradingState s) noexcept
{
    return s == d::ReachableTradingState::PAPER || s == d::ReachableTradingState::SHADOW;
}

// States from which trading can resume only after a reconciliation MATCH and
// a human enable (INV-16): the start-up states, RECONCILING, HALTED, and
// DISABLED (left only by restart).
bool needs_reconciliation(d::ReachableTradingState s) noexcept
{
    switch (s) {
    case d::ReachableTradingState::BOOT:
    case d::ReachableTradingState::SELF_TEST:
    case d::ReachableTradingState::DATA_WARMUP:
    case d::ReachableTradingState::RECONCILING:
    case d::ReachableTradingState::HALTED:
    case d::ReachableTradingState::DISABLED:
        return true;
    case d::ReachableTradingState::REPLAY:
    case d::ReachableTradingState::PAPER:
    case d::ReachableTradingState::SHADOW:
        return false;
    }
    return true;
}

template <typename T> bool contains(const std::vector<T>& items, const T& value)
{
    return std::find(items.begin(), items.end(), value) != items.end();
}

// Trading-state trigger for a journaled decision's codes (fail_closed).
std::optional<d::FailClosedCause> cause_for(const std::vector<Code>& codes,
                                            d::ReachableTradingState state) noexcept
{
    if (!is_operating_mode(state)) {
        return std::nullopt;
    }
    if (std::find(codes.begin(), codes.end(), Code::RMS_CONFIG_INVALID) != codes.end()) {
        return d::FailClosedCause::CONFIG_MISMATCH;  // Disables: takes precedence.
    }
    for (const Code code : codes) {
        switch (code) {
        case Code::RMS_KILL_SWITCH:
            return d::FailClosedCause::KILL_SWITCH;
        case Code::RMS_AUDIT_UNAVAILABLE:
            return d::FailClosedCause::JOURNAL_WRITE_FAILURE;
        case Code::RMS_TIME_UNRELIABLE:
            return d::FailClosedCause::TIME_UNRELIABLE;
        case Code::RMS_EXECUTION_DEGRADED:
            return d::FailClosedCause::EXECUTION_DISCONNECT;
        default:
            break;
        }
    }
    return std::nullopt;
}

}  // namespace

std::optional<d::Sha256Digest> compute_config_checksum(const RiskConfig& config) noexcept
{
    try {
        return checksum_of(config);
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<ConfigError> validate_risk_config(const RiskConfig& config,
                                                const d::ConfigRecord& approved) noexcept
{
    return validate(config, approved);
}

// ---------------------------------------------------------------------------
// Counter
// ---------------------------------------------------------------------------

RiskEngine::Counter::Counter(std::uint64_t first) noexcept
{
    if (first != 0) {
        next_ = first;
    }
}

bool RiskEngine::Counter::has(std::uint64_t n) const noexcept
{
    if (n == 0) {
        return true;
    }
    return next_.has_value() && *next_ <= std::numeric_limits<std::uint64_t>::max() - (n - 1u);
}

std::optional<std::uint64_t> RiskEngine::Counter::take() noexcept
{
    const std::optional<std::uint64_t> value = next_;
    if (value) {
        if (*value == std::numeric_limits<std::uint64_t>::max()) {
            next_.reset();
        } else {
            next_ = *value + 1u;
        }
    }
    return value;
}

// ---------------------------------------------------------------------------
// RiskEngine
// ---------------------------------------------------------------------------

// Codes recorded by one evaluation, and values later steps reuse.
struct RiskEngine::Checks {
    std::array<bool, 22> failed{};

    void fail(Code code) noexcept { failed[static_cast<std::size_t>(code)] = true; }

    bool has(Code code) const noexcept { return failed[static_cast<std::size_t>(code)]; }

    // Failing codes in check_order.
    std::vector<Code> ordered() const
    {
        std::vector<Code> codes;
        for (const Code code : check_order) {
            if (has(code)) {
                codes.push_back(code);
            }
        }
        return codes;
    }
};

RiskEngine::RiskEngine(audit::JournalWriter& journal, const d::Clock& clock, RiskConfig config,
                       d::ConfigRecord approved, EngineIdentity identity) noexcept
    : journal_{journal}, clock_{clock}, config_{std::move(config)}, approved_{std::move(approved)},
      config_error_{validate(config_, approved_)}, producer_{identity.producer},
      contract_ids_{identity.first_contract_id.value()},
      sequences_{identity.first_sequence.value()},
      decision_ids_{identity.first_decision_id.value()},
      order_ids_{identity.first_client_order_id.value()}
{
}

RiskEvaluationResult RiskEngine::evaluate_order(const RiskInputs& inputs,
                                                d::ReachableTradingState trading_state) noexcept
{
    try {
        return evaluate(inputs, trading_state);
    } catch (...) {
        return RiskEvaluationResult{EvaluationStatus::INTERNAL_FAILURE,
                                    std::nullopt,
                                    std::nullopt,
                                    false,
                                    std::nullopt,
                                    std::nullopt};
    }
}

std::optional<d::ContractHeader> RiskEngine::next_header(d::Timestamp now)
{
    const auto id = contract_ids_.take();
    const auto sequence = sequences_.take();
    if (!id || !sequence) {
        return std::nullopt;
    }
    auto header =
        d::ContractHeader::create(d::ContractId{*id}, producer_, d::SequenceNumber{*sequence}, now);
    if (!header.has_value()) {
        return std::nullopt;
    }
    return header.value();
}

RiskEngine::Checks RiskEngine::run_checks(const RiskInputs& in, d::ReachableTradingState state,
                                          d::Timestamp now)
{
    Checks c;
    const d::OrderTerms& terms = in.intent.terms();
    const d::Money zero_money = d::Money::from_units(0);

    // 1. Trading state, kill switch, audit, time, config, reconciliation.
    if (!is_operating_mode(state)) {
        c.fail(Code::RMS_TRADING_DISABLED);
    }
    // An unknown latch epoch is treated as an active kill switch (TPLAT-052).
    if (in.kill_switch_active || !in.kill_switch_epoch.is_valid()) {
        c.fail(Code::RMS_KILL_SWITCH);
    }
    if (journal_.halted()) {
        c.fail(Code::RMS_AUDIT_UNAVAILABLE);
    }
    if (in.time_health != d::TimeHealth::RELIABLE || (last_reading_ && now < *last_reading_)) {
        c.fail(Code::RMS_TIME_UNRELIABLE);
    }
    if (config_error_) {
        c.fail(Code::RMS_CONFIG_INVALID);
    }
    if (in.unresolved_order_count > 0u || needs_reconciliation(state)) {
        c.fail(Code::RMS_RECONCILIATION_REQUIRED);
    }

    // 2. Execution health.
    if (in.execution_health != ExecutionHealth::HEALTHY) {
        c.fail(Code::RMS_EXECUTION_DEGRADED);
    }

    // 3. Duplicates (need no limits).
    if (seen_intents_.count(in.intent.intent_id().value()) != 0u) {
        c.fail(Code::RMS_DUPLICATE_INTENT);
    }
    const auto candidate_order = order_ids_.peek();
    if (candidate_order &&
        std::find(in.live_client_order_ids.begin(), in.live_client_order_ids.end(),
                  d::OrderId{*candidate_order}) != in.live_client_order_ids.end()) {
        c.fail(Code::RMS_DUPLICATE_ORDER);
    }

    // Without a valid config there are no limits to check against.
    if (config_error_) {
        return c;
    }
    const RiskConfig& cfg = config_;

    // 3. Allow-lists (INV-05). The mode is checked only in an operating mode.
    if (!contains(*cfg.allowed_instruments, terms.instrument()) ||
        !contains(*cfg.allowed_strategies, terms.strategy()) ||
        !contains(*cfg.allowed_order_types, terms.type()) ||
        (is_operating_mode(state) && !contains(*cfg.allowed_modes, state))) {
        c.fail(Code::RMS_INSTRUMENT_DENIED);
    }

    // 4. Market freshness and validity (INV-06), price bounds (INV-07).
    std::optional<d::Price> reference;
    if (in.market.instrument() != terms.instrument() || !in.market.validity().all_valid()) {
        c.fail(Code::RMS_MARKET_INVALID);
    } else if (in.market.last_valid_price() &&
               *in.market.last_valid_price() > d::Price::from_units(0)) {
        reference = in.market.last_valid_price();
    } else {
        c.fail(Code::RMS_MARKET_INVALID);
    }
    if (now < in.market.as_of()) {
        c.fail(Code::RMS_MARKET_INVALID);  // Snapshot from the future.
    } else {
        const auto since = now.checked_since(in.market.as_of());
        const auto age = since ? in.market.age().checked_add(*since) : std::nullopt;
        if (!age || *age > *cfg.max_market_data_age) {
            c.fail(Code::RMS_MARKET_STALE);
        }
    }
    const std::uint32_t bps = *cfg.max_price_deviation_bps;
    if (!reference) {
        c.fail(Code::RMS_PRICE_BAND);  // No reference.
    } else if (terms.type() == d::OrderType::LIMIT) {
        const d::Price limit = *terms.limit_price();  // Present for LIMIT (OrderTerms).
        if (!(limit > d::Price::from_units(0)) || !within_band(limit, *reference, bps)) {
            c.fail(Code::RMS_PRICE_BAND);
        }
    }

    // 5. Order size, notional, open orders, rate (INV-08).
    const d::Quantity qty = terms.quantity();
    if (qty < *cfg.min_order_quantity || qty > *cfg.max_order_quantity ||
        qty.value() % cfg.lot_size->value() != 0) {
        c.fail(Code::RMS_ORDER_SIZE);
    }
    std::optional<d::Price> order_price;
    if (terms.type() == d::OrderType::LIMIT) {
        order_price = terms.limit_price();
    } else if (reference) {
        order_price = market_order_price(*reference, bps);
    }
    std::optional<d::Money> notional;
    if (order_price && *order_price > d::Price::from_units(0)) {
        notional = d::checked_notional(*order_price, qty);
    }
    if (!notional || *notional > *cfg.max_order_notional) {
        c.fail(Code::RMS_NOTIONAL_LIMIT);
    }
    if (in.open_order_count >= *cfg.max_open_orders) {
        c.fail(Code::RMS_OPEN_ORDER_LIMIT);
    }
    // Window (now - window, now]: drop approvals at or before its start. If
    // the start does not fit in int64, nothing is dropped (stricter).
    const auto window_start = now.checked_add(d::Duration{-cfg.order_rate_window->nanoseconds()});
    if (window_start) {
        while (!approvals_.empty() && approvals_.front() <= *window_start) {
            approvals_.pop_front();
        }
    }
    if (approvals_.size() >= *cfg.max_orders_per_window) {
        c.fail(Code::RMS_ORDER_RATE);
    }

    // 6. Position, exposure, loss, drawdown, margin (INV-09, INV-10, INV-11).
    const bool buy = terms.side() == d::Side::BUY;
    const d::Quantity net = in.position.net_position();
    const bool position_input_ok = in.position.instrument() == terms.instrument() &&
                                   !in.working_buy_quantity.is_negative() &&
                                   !in.working_sell_quantity.is_negative();
    bool position_ok = false;
    if (position_input_ok) {
        // Worst case if every working order and this order fill.
        const auto buys = in.working_buy_quantity.checked_add(buy ? qty : d::Quantity{0});
        const auto sells = in.working_sell_quantity.checked_add(buy ? d::Quantity{0} : qty);
        const auto long_side = buys ? net.checked_add(*buys) : std::nullopt;
        const auto short_side = sells ? net.checked_sub(*sells) : std::nullopt;
        const auto long_abs = long_side ? checked_abs(long_side->value()) : std::nullopt;
        const auto short_abs = short_side ? checked_abs(short_side->value()) : std::nullopt;
        position_ok = long_abs && short_abs && *long_abs <= cfg.max_position->value() &&
                      *short_abs <= cfg.max_position->value();
    }
    if (!position_ok) {
        c.fail(Code::RMS_POSITION_LIMIT);
    }

    bool exposure_ok = false;
    if (notional && in.gross_exposure >= zero_money) {
        const auto gross_after = in.gross_exposure.checked_add(*notional);
        const auto net_after =
            buy ? in.net_exposure.checked_add(*notional) : in.net_exposure.checked_sub(*notional);
        const auto net_abs = net_after ? checked_abs(net_after->units()) : std::nullopt;
        exposure_ok = gross_after && net_abs && *gross_after <= *cfg.max_gross_exposure &&
                      *net_abs <= cfg.max_net_exposure->units();
    }
    if (!exposure_ok) {
        c.fail(Code::RMS_EXPOSURE_LIMIT);
    }

    // Risk-reducing: this order and the working orders on its side, all
    // filled, only move the position toward zero without crossing it.
    bool reducing = false;
    if (position_input_ok) {
        const auto same_side =
            (buy ? in.working_buy_quantity : in.working_sell_quantity).checked_add(qty);
        if (same_side) {
            reducing = buy ? net.is_negative() && same_side->value() <= -net.value()
                           : net.is_positive() && same_side->value() <= net.value();
        }
    }
    const bool reduce_only = *cfg.loss_breach_policy == LossBreachPolicy::REDUCE_ONLY;
    const auto breached = [&](d::Money amount, d::Money limit) {
        if (amount < zero_money) {
            return true;  // Invalid input: fail closed.
        }
        return amount >= limit && !(reduce_only && reducing);
    };
    if (breached(in.daily_loss, *cfg.max_daily_loss)) {
        c.fail(Code::RMS_DAILY_LOSS);
    }
    if (breached(in.drawdown, *cfg.max_drawdown)) {
        c.fail(Code::RMS_DRAWDOWN);
    }

    bool margin_ok = false;
    if (in.margin && in.margin->available >= zero_money && in.margin->required >= zero_money) {
        const auto needed = in.margin->required.checked_add(*cfg.min_margin_buffer);
        margin_ok = needed && *needed <= in.margin->available;
    }
    if (!margin_ok) {
        c.fail(Code::RMS_MARGIN);
    }
    return c;
}

RiskEvaluationResult RiskEngine::evaluate(const RiskInputs& in, d::ReachableTradingState state)
{
    RiskEvaluationResult result{EvaluationStatus::INTERNAL_FAILURE,
                                std::nullopt,
                                std::nullopt,
                                false,
                                std::nullopt,
                                std::nullopt};

    // Room for a decision, a possible audit-failure decision, and a request.
    if (!producer_.is_valid() || !contract_ids_.has(2) || !sequences_.has(2) ||
        !decision_ids_.has(2) || !order_ids_.has(1)) {
        return result;
    }

    const d::Timestamp now = clock_.now();
    const Checks checks = run_checks(in, state, now);
    if (!last_reading_ || now > *last_reading_) {
        last_reading_ = now;
    }
    seen_intents_.insert(in.intent.intent_id().value());

    std::vector<Code> codes = checks.ordered();
    const std::optional<d::ConfigRecord> record =
        config_error_ ? std::nullopt : std::optional<d::ConfigRecord>{approved_};

    std::optional<d::Timestamp> expires_at;
    if (codes.empty()) {
        expires_at = now.checked_add(*config_.decision_ttl);
        if (!expires_at) {
            codes.push_back(Code::RMS_TIME_UNRELIABLE);  // The clock reading is unusable.
        }
    }

    const auto make_decision =
        [&](const std::vector<Code>& decision_codes) -> std::optional<d::RiskDecision> {
        const auto header = next_header(now);
        const auto decision_id = decision_ids_.take();
        if (!header || !decision_id) {
            return std::nullopt;
        }
        auto decision =
            decision_codes.empty()
                ? d::RiskDecision::approve(*header, d::RiskDecisionId{*decision_id}, in.intent,
                                           *record, now, *expires_at)
                : d::RiskDecision::reject(
                      *header, d::RiskDecisionId{*decision_id}, in.intent, decision_codes.front(),
                      std::vector<Code>(decision_codes.begin() + 1, decision_codes.end()), record,
                      now);
        if (!decision.has_value()) {
            return std::nullopt;
        }
        return decision.value();
    };

    std::optional<d::RiskDecision> decision = make_decision(codes);
    if (!decision) {
        return result;
    }

    // Journal before release (INV-14). An approval records the client order ID
    // its request will carry: the next value of order_ids_, taken below
    // (RISK_DECISION format version 2; TPLAT-022).
    const std::optional<d::OrderId> client_order_id =
        decision->is_approved() && order_ids_.peek()
            ? std::optional<d::OrderId>{d::OrderId{*order_ids_.peek()}}
            : std::nullopt;
    auto entry = audit::risk_decision_entry(*decision, client_order_id);
    std::optional<audit::JournalFailure> failure;
    if (!entry.has_value()) {
        failure = entry.failure();
    } else {
        const auto appended = journal_.append(entry.value());
        if (!appended.has_value()) {
            failure = appended.failure();
        }
    }

    if (failure) {
        // Not durable: replace the decision with a rejection that records
        // RMS_AUDIT_UNAVAILABLE, under a new decision ID (the failed record
        // may still be on disk after a sync failure).
        Checks with_audit;
        for (const Code code : codes) {
            with_audit.fail(code);
        }
        with_audit.fail(Code::RMS_AUDIT_UNAVAILABLE);
        result.decision = make_decision(with_audit.ordered());
        result.status = result.decision ? EvaluationStatus::AUDIT_UNAVAILABLE
                                        : EvaluationStatus::INTERNAL_FAILURE;
        result.fail_closed = audit::fail_closed_cause(*failure);
        result.journal_failure = failure;
        return result;
    }

    result.journaled = true;
    result.fail_closed = cause_for(codes, state);
    if (!decision->is_approved()) {
        result.status = EvaluationStatus::REJECTED;
        result.decision = std::move(decision);
        return result;
    }

    // Approved and durable: issue the request (rule R2).
    const auto header = next_header(now);
    const auto order_id = order_ids_.take();
    if (header && order_id) {
        auto request = ExecutionRequestIssuer::issue(*header, d::OrderId{*order_id}, *decision,
                                                     in.kill_switch_epoch, now);
        if (request.has_value()) {
            approvals_.push_back(now);
            result.status = EvaluationStatus::APPROVED;
            result.request = request.value();
        }
    }
    result.decision = std::move(decision);
    return result;
}

}  // namespace trading_platform::rms
