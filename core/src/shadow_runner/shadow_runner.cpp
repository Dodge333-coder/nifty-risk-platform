// SHADOW-mode orchestration (TPLAT-042). See
// include/trading_platform/shadow/shadow_runner.hpp for the rules.

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/execution/execution_port.hpp>
#include <trading_platform/kill_switch/kill_switch.hpp>
#include <trading_platform/market_data/market_data_port.hpp>
#include <trading_platform/observability/observability.hpp>
#include <trading_platform/reconciliation/reconciliation_engine.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/rms/risk_engine.hpp>
#include <trading_platform/shadow/shadow_runner.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace trading_platform::shadow {

namespace d = domain;

namespace {

using State = d::ReachableTradingState;

constexpr std::uint64_t u64_max = std::numeric_limits<std::uint64_t>::max();

void bump(std::uint64_t& counter) noexcept
{
    if (counter != u64_max) {
        ++counter;
    }
}

void put_u8(std::vector<std::uint8_t>& out, std::uint8_t v) { out.push_back(v); }

void put_u64(std::vector<std::uint8_t>& out, std::uint64_t v)
{
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

void put_i64(std::vector<std::uint8_t>& out, std::int64_t v)
{
    put_u64(out, static_cast<std::uint64_t>(v));
}

// Errors after which the source fails every call (market_data_port.hpp).
// TIME_OVERFLOW is included: the age of the data cannot be judged.
bool latches(market_data::MarketDataError error) noexcept
{
    using E = market_data::MarketDataError;
    switch (error) {
    case E::CLOCK_REGRESSION:
    case E::ADAPTER_FAILED:
    case E::RESOURCE_EXHAUSTED:
    case E::IDENTITY_EXHAUSTED:
    case E::TIME_OVERFLOW:
        return true;
    case E::INVALID_INSTRUMENT:
    case E::ALREADY_SUBSCRIBED:
    case E::NOT_SUBSCRIBED:
    case E::NO_DATA:
    case E::SEQUENCE_REGRESSION:
    case E::FUTURE_EVENT:
    case E::RECORD_MALFORMED:
        return false;
    }
    return true;  // Undefined value: fail closed.
}

// Next value of a forward-only counter; empty once exhausted.
std::optional<std::uint64_t> take(std::optional<std::uint64_t>& counter) noexcept
{
    if (!counter) {
        return std::nullopt;
    }
    const std::uint64_t v = *counter;
    counter = v == u64_max ? std::nullopt : std::optional<std::uint64_t>{v + 1u};
    return v;
}

std::optional<std::size_t> code_index(d::RejectionCode code) noexcept
{
    for (std::size_t i = 0; i < d::all_rejection_codes.size(); ++i) {
        if (d::all_rejection_codes[i] == code) {
            return i;
        }
    }
    return std::nullopt;
}

void add_line(std::string& out, std::string_view name, std::uint64_t value)
{
    out += name;
    out += ' ';
    out += std::to_string(value);
    out += '\n';
}

}  // namespace

// ---------------------------------------------------------------------------
// MARKET_EVENT payload
// ---------------------------------------------------------------------------

std::optional<std::vector<std::uint8_t>>
encode_market_event_record(const d::MarketEvent& event,
                           std::optional<market_data::MarketDataError> outcome) noexcept
{
    try {
        std::vector<std::uint8_t> out;
        out.reserve(market_event_payload_bytes);
        put_u8(out, market_event_format_version);
        put_u64(out, event.header().id().value());
        put_u64(out, event.header().producer().value());
        put_u64(out, event.header().sequence().value());
        put_i64(out, event.header().produced_at().nanoseconds_since_epoch());
        put_u64(out, event.instrument().value());
        put_u8(out, static_cast<std::uint8_t>(event.type()));
        put_i64(out, event.price().units());
        put_i64(out, event.size().value());
        put_i64(out, event.exchange_time().nanoseconds_since_epoch());
        put_i64(out, event.receive_time().nanoseconds_since_epoch());
        put_u64(out, event.feed_sequence().value());
        put_u8(out, outcome ? static_cast<std::uint8_t>(1u + static_cast<unsigned>(*outcome))
                            : std::uint8_t{0});
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

// ---------------------------------------------------------------------------
// ShadowExecutionPort
// ---------------------------------------------------------------------------

std::optional<execution::ExecutionError>
ShadowExecutionPort::submit(const d::ExecutionRequest& /*request*/) noexcept
{
    bump(submits_);
    return execution::ExecutionError::VENUE_UNREACHABLE;
}

std::optional<execution::ExecutionError>
ShadowExecutionPort::request_cancel(d::OrderId /*client_order_id*/) noexcept
{
    bump(cancels_);
    return execution::ExecutionError::VENUE_UNREACHABLE;
}

execution::EventBatch ShadowExecutionPort::advance_to(d::Timestamp /*now*/) noexcept
{
    bump(advances_);
    try {
        return execution::EventBatch{std::vector<d::OrderEvent>{}};
    } catch (...) {
        return execution::EventBatch{execution::ExecutionError::RESOURCE_EXHAUSTED};
    }
}

// ---------------------------------------------------------------------------
// ShadowRunner
// ---------------------------------------------------------------------------

void ShadowRunner::EmergencyForwarder::record_emergency(
    const kill_switch::EmergencyRecord& record) noexcept
{
    next_->record_emergency(record);
    collector_->observe_emergency_record(record.type, record.at);
}

ShadowRunner::ShadowRunner(ShadowConfig config, audit::JournalWriter& journal,
                           const d::Clock& clock, market_data::MarketDataPort& market,
                           IntentSource& intents, kill_switch::SecondarySink& secondary,
                           observability::AlertSink* alerts) noexcept
    : config_{std::move(config)}, journal_{journal}, clock_{clock}, market_{market},
      intents_{intents},
      trading_{d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, clock.now())},
      collector_{config_.observability, alerts}, secondary_{secondary, collector_}
{
}

bool ShadowRunner::kill_switch_active() const noexcept
{
    return kill_switch_.has_value() && kill_switch_->is_active();
}

bool ShadowRunner::halted_or_disabled() const noexcept
{
    const State s = trading_.reachable_state();
    return s == State::HALTED || s == State::DISABLED;
}

bool ShadowRunner::validate_config() const noexcept
{
    const ShadowIdentity& id = config_.identity;
    const d::ProducerId producers[] = {id.runner, id.config, id.kill_switch, id.rms.producer};
    for (std::size_t i = 0; i < std::size(producers); ++i) {
        if (!producers[i].is_valid()) {
            return false;
        }
        for (std::size_t j = i + 1; j < std::size(producers); ++j) {
            if (producers[i] == producers[j]) {
                return false;
            }
        }
    }
    if (!id.first_contract_id.is_valid() || !id.first_intent_id.is_valid() ||
        !id.rms.first_contract_id.is_valid() || !id.rms.first_sequence.is_valid() ||
        !id.rms.first_decision_id.is_valid() || !id.rms.first_client_order_id.is_valid()) {
        return false;
    }
    if (config_.instruments.empty()) {
        return false;
    }
    for (std::size_t i = 0; i < config_.instruments.size(); ++i) {
        if (!config_.instruments[i].is_valid()) {
            return false;
        }
        for (std::size_t j = i + 1; j < config_.instruments.size(); ++j) {
            if (config_.instruments[i] == config_.instruments[j]) {
                return false;
            }
        }
    }
    return config_.stale_halt_age.nanoseconds() > 0 &&
           config_.max_clock_forward_jump.nanoseconds() > 0;
}

std::optional<ShadowError> ShadowRunner::start() noexcept
{
    if (started_) {
        return ShadowError::ALREADY_STARTED;
    }
    started_ = true;
    const d::Timestamp now = clock_.now();
    try {
        if (!validate_config()) {
            return fail_start(d::TradingEvent::BOOT_FAILED, ShadowError::INVALID_CONFIG, now);
        }
        time_ = d::TimeReliabilityMonitor::create(config_.max_clock_forward_jump);
        // The runner never sends a request (SHADOW), so its latch epochs only
        // need to be valid; they start at 1 (TPLAT-052).
        auto kill = kill_switch::KillSwitchController::create(journal_, port_, secondary_, clock_,
                                                              config_.identity.kill_switch,
                                                              d::KillSwitchEpoch{1});
        auto recon = reconciliation::ReconciliationEngine::create(
            clock_, config_.identity.reconciliation, config_.reconciliation_policy);
        if (!time_ || !kill || !recon) {
            return fail_start(d::TradingEvent::BOOT_FAILED, ShadowError::INVALID_CONFIG, now);
        }
        (void)time_->observe(now);
        kill_switch_.emplace(std::move(*kill));
        reconciliation_.emplace(std::move(*recon));
        next_contract_ = config_.identity.first_contract_id.value();
        next_intent_ = config_.identity.first_intent_id.value();

        if (const auto error = load_config(now)) {
            return error;
        }
        apply(d::TradingInput::signal(d::TradingEvent::CONFIG_LOADED, now));
        if (trading_.reachable_state() != State::SELF_TEST) {
            return ShadowError::FAIL_CLOSED;
        }

        // Self-tests: the journal accepts records, the latch is clear, and
        // every instrument subscribes.
        bool passed = !journal_.halted() && !kill_switch_->is_active();
        for (const d::InstrumentId instrument : config_.instruments) {
            if (market_.subscribe(instrument).has_value()) {
                passed = false;
            } else {
                warm_[instrument.value()] = false;
            }
        }
        if (!passed) {
            return fail_start(d::TradingEvent::SELF_TEST_FAILED, ShadowError::SELF_TEST_FAILED,
                              now);
        }
        apply(d::TradingInput::signal(d::TradingEvent::SELF_TESTS_PASSED, now));
        if (trading_.reachable_state() != State::DATA_WARMUP) {
            return ShadowError::FAIL_CLOSED;
        }
        return std::nullopt;
    } catch (...) {
        bump(summary_.internal_failures);
        fail_closed(d::FailClosedCause::KILL_SWITCH, now);
        return ShadowError::RESOURCE_EXHAUSTED;
    }
}

std::optional<ShadowError> ShadowRunner::fail_start(d::TradingEvent event, ShadowError error,
                                                    d::Timestamp now) noexcept
{
    apply(d::TradingInput::signal(event, now));
    return error;
}

std::optional<ShadowError> ShadowRunner::load_config(d::Timestamp now) noexcept
{
    const auto boot_failed = [&](ShadowError error) {
        return fail_start(d::TradingEvent::BOOT_FAILED, error, now);
    };
    try {
        const ShadowIdentity& id = config_.identity;
        const auto text_sha = rms::config_text_sha256(config_.risk_config_text);
        if (!text_sha) {
            return boot_failed(ShadowError::CONFIG_REJECTED);
        }
        const auto parsed = rms::parse_risk_config(config_.risk_config_text, config_.approval);
        const auto validation = rms::config_lifecycle_record(
            audit::ConfigLifecycleStage::VALIDATION, *text_sha, config_.approval, parsed);
        if (!validation) {
            bump(summary_.internal_failures);
            return boot_failed(ShadowError::RESOURCE_EXHAUSTED);
        }
        if (!append(audit::config_lifecycle_entry(*validation, now, id.config))) {
            return boot_failed(ShadowError::JOURNAL_FAILED);
        }
        if (!parsed.has_value()) {
            return boot_failed(ShadowError::CONFIG_REJECTED);
        }
        auto activated = rms::activate_risk_config(parsed.value(), now);
        const auto activation = rms::config_lifecycle_record(
            audit::ConfigLifecycleStage::ACTIVATION, *text_sha, config_.approval, activated);
        if (!activation) {
            bump(summary_.internal_failures);
            return boot_failed(ShadowError::RESOURCE_EXHAUSTED);
        }
        if (!append(audit::config_lifecycle_entry(*activation, now, id.config))) {
            return boot_failed(ShadowError::JOURNAL_FAILED);
        }
        if (!activated.has_value()) {
            return boot_failed(ShadowError::CONFIG_REJECTED);
        }
        loaded_ = std::move(activated).value();
        // A runner that can only reach SHADOW refuses any other mode at boot.
        if (loaded_->config.mode != State::SHADOW) {
            return boot_failed(ShadowError::CONFIG_REJECTED);
        }
        rms_.emplace(journal_, clock_, loaded_->config, loaded_->record, id.rms);
        if (rms_->config_error().has_value()) {
            return boot_failed(ShadowError::CONFIG_REJECTED);
        }
        return std::nullopt;
    } catch (...) {
        bump(summary_.internal_failures);
        return boot_failed(ShadowError::RESOURCE_EXHAUSTED);
    }
}

std::optional<ShadowError> ShadowRunner::check_time(d::Timestamp now) noexcept
{
    if (!time_) {
        return std::nullopt;
    }
    if (time_->observe(now) != d::TimeHealth::RELIABLE && !halted_or_disabled()) {
        fail_closed(d::FailClosedCause::TIME_UNRELIABLE, now);
        return ShadowError::FAIL_CLOSED;
    }
    return std::nullopt;
}

std::optional<ShadowError> ShadowRunner::market_failure(market_data::MarketDataError error,
                                                        d::Timestamp now) noexcept
{
    if (!latches(error)) {
        return ShadowError::MARKET_DATA_REFUSED;
    }
    if (!halted_or_disabled()) {
        fail_closed(d::FailClosedCause::MARKET_DATA_INVALID, now);
    }
    return ShadowError::FAIL_CLOSED;
}

std::optional<ShadowError> ShadowRunner::on_market_event(const d::MarketEvent& event) noexcept
{
    if (!started_) {
        return ShadowError::NOT_STARTED;
    }
    const State entry = trading_.reachable_state();
    if (entry == State::BOOT || entry == State::SELF_TEST || entry == State::DISABLED) {
        return ShadowError::WRONG_STATE;
    }
    const d::Timestamp now = clock_.now();
    try {
        if (const auto error = check_time(now)) {
            return error;
        }
        bump(summary_.market_events);
        const auto refused = market_.on_event(event);
        const auto payload = encode_market_event_record(event, refused);
        if (!payload) {
            bump(summary_.internal_failures);
            fail_closed(d::FailClosedCause::KILL_SWITCH, now);
            return ShadowError::RESOURCE_EXHAUSTED;
        }
        if (!append(audit::JournalEntry{now, config_.identity.runner,
                                        d::AuditEventType::MARKET_EVENT, *payload})) {
            fail_closed(d::FailClosedCause::JOURNAL_WRITE_FAILURE, now);
            return ShadowError::JOURNAL_FAILED;
        }
        collector_.observe(event);
        if (refused) {
            bump(summary_.market_events_refused);
            return market_failure(*refused, now);
        }
        bump(summary_.market_events_applied);

        const market_data::MarketStateResult snapshot = market_.snapshot(event.instrument());
        if (!snapshot.has_value()) {
            return market_failure(snapshot.error(), now);
        }
        const d::MarketState& state = snapshot.value();
        bump(summary_.market_states);
        collector_.observe(state);

        switch (trading_.reachable_state()) {
        case State::DATA_WARMUP:
            return warm_up(state, now);
        case State::SHADOW:
            if (state.age() > config_.stale_halt_age) {
                fail_closed(d::FailClosedCause::MARKET_DATA_INVALID, now);
                return ShadowError::FAIL_CLOSED;
            }
            return evaluate(state, now);
        case State::HALTED:
            return evaluate(state, now);
        case State::BOOT:
        case State::SELF_TEST:
        case State::REPLAY:
        case State::PAPER:
        case State::RECONCILING:
        case State::DISABLED:
            break;
        }
        return std::nullopt;
    } catch (...) {
        bump(summary_.internal_failures);
        fail_closed(d::FailClosedCause::KILL_SWITCH, now);
        return ShadowError::RESOURCE_EXHAUSTED;
    }
}

std::optional<ShadowError> ShadowRunner::warm_up(const d::MarketState& state,
                                                 d::Timestamp now) noexcept
{
    const auto it = warm_.find(state.instrument().value());
    if (it == warm_.end()) {
        return std::nullopt;
    }
    it->second = state.validity().all_valid() && state.age() <= config_.stale_halt_age;
    for (const auto& [instrument, warm] : warm_) {
        if (!warm) {
            return std::nullopt;
        }
    }
    apply(d::TradingInput::signal(d::TradingEvent::WARMUP_COMPLETE, now));
    return trading_.reachable_state() == State::RECONCILING
               ? std::nullopt
               : std::optional<ShadowError>{ShadowError::FAIL_CLOSED};
}

std::optional<ShadowError> ShadowRunner::evaluate(const d::MarketState& state,
                                                  d::Timestamp now) noexcept
{
    if (!rms_ || !time_) {
        return ShadowError::NOT_STARTED;
    }
    try {
        const std::optional<IntentProposal> proposal = intents_.propose(state);
        if (!proposal) {
            return std::nullopt;
        }
        bump(summary_.intents_proposed);
        const auto intent_header = next_header(now);
        const auto position_header = next_header(now);
        const auto intent_id = take(next_intent_);
        if (!intent_header || !position_header || !intent_id) {
            fail_closed(d::FailClosedCause::KILL_SWITCH, now);
            return ShadowError::IDENTITY_EXHAUSTED;
        }
        const auto terms = d::OrderTerms::create(
            state.instrument(), proposal->strategy, proposal->side, proposal->quantity,
            proposal->order_type, proposal->limit_price, proposal->time_in_force);
        if (!terms.has_value()) {
            bump(summary_.proposals_invalid);
            return std::nullopt;
        }
        const auto intent =
            d::OrderIntent::create(*intent_header, d::IntentId{*intent_id}, terms.value());
        // Nothing is ever sent, so the internal position is flat with no
        // working orders.
        const auto position = d::PositionSnapshot::create(
            *position_header, state.instrument(), d::PositionSource::INTERNAL, d::Quantity{0}, 0u,
            d::Money::from_units(0), d::Money::from_units(0), now);
        if (!intent.has_value() || !position.has_value()) {
            bump(summary_.proposals_invalid);
            return std::nullopt;
        }

        const audit::RiskEvaluationInputRecord input{
            trading_.reachable_state(),
            intent.value(),
            state,
            position.value(),
            d::Quantity{0},
            d::Quantity{0},
            0u,
            0u,
            {},
            d::Money::from_units(0),
            d::Money::from_units(0),
            d::Money::from_units(0),
            d::Money::from_units(0),
            config_.margin ? std::optional<audit::MarginRecord>{audit::MarginRecord{
                                 config_.margin->available, config_.margin->required}}
                           : std::nullopt,
            kill_switch_active(),
            // The controller exists once started; zero (RMS rejects it) otherwise.
            kill_switch_.has_value() ? kill_switch_->epoch() : d::KillSwitchEpoch{0},
            static_cast<std::uint8_t>(rms::ExecutionHealth::HEALTHY),
            time_->status(),
        };
        // Journaled before RMS appends its decision (INV-02 replay).
        if (!append(audit::risk_evaluation_input_entry(input, now, config_.identity.runner))) {
            fail_closed(d::FailClosedCause::JOURNAL_WRITE_FAILURE, now);
            return ShadowError::JOURNAL_FAILED;
        }

        const rms::RiskInputs inputs{
            input.intent,
            input.market,
            input.position,
            input.working_buy_quantity,
            input.working_sell_quantity,
            input.open_order_count,
            input.unresolved_order_count,
            std::span<const d::OrderId>{input.live_client_order_ids},
            input.gross_exposure,
            input.net_exposure,
            input.daily_loss,
            input.drawdown,
            config_.margin,
            input.kill_switch_active,
            *input.kill_switch_epoch,
            rms::ExecutionHealth::HEALTHY,
            input.time_health,
        };
        const rms::RiskEvaluationResult result = rms_->evaluate_order(inputs, input.trading_state);
        bump(summary_.evaluations);
        switch (result.status) {
        case rms::EvaluationStatus::APPROVED:
            bump(summary_.approvals);
            break;
        case rms::EvaluationStatus::REJECTED:
            bump(summary_.rejections);
            break;
        case rms::EvaluationStatus::AUDIT_UNAVAILABLE:
        case rms::EvaluationStatus::INTERNAL_FAILURE:
            bump(summary_.evaluation_failures);
            break;
        }
        if (result.decision) {
            collector_.observe(*result.decision);
            if (const auto primary = result.decision->primary_code()) {
                if (const auto index = code_index(*primary)) {
                    bump(summary_.rejections_by_primary_code[*index]);
                }
            }
        }
        // SHADOW: the request is withheld here and never passed anywhere.
        std::optional<d::OrderId> withheld;
        if (result.request) {
            bump(summary_.requests_withheld);
            withheld = result.request->client_order_id();
        }
        decisions_.push_back(ShadowDecision{
            input.intent.intent_id(),
            state.instrument(),
            proposal->side,
            proposal->quantity,
            proposal->order_type,
            proposal->limit_price,
            d::to_global(input.trading_state),
            result.status,
            result.decision ? result.decision->primary_code() : std::nullopt,
            result.decision ? result.decision->secondary_codes() : std::vector<d::RejectionCode>{},
            now,
            withheld,
        });
        if (result.fail_closed && !halted_or_disabled()) {
            fail_closed(*result.fail_closed, now);
            return ShadowError::FAIL_CLOSED;
        }
        return std::nullopt;
    } catch (...) {
        bump(summary_.internal_failures);
        fail_closed(d::FailClosedCause::KILL_SWITCH, now);
        return ShadowError::RESOURCE_EXHAUSTED;
    }
}

std::optional<ShadowError> ShadowRunner::heartbeat() noexcept
{
    if (!started_) {
        return ShadowError::NOT_STARTED;
    }
    const State entry = trading_.reachable_state();
    if (entry == State::BOOT || entry == State::SELF_TEST || entry == State::DISABLED) {
        return ShadowError::WRONG_STATE;
    }
    const d::Timestamp now = clock_.now();
    if (const auto error = check_time(now)) {
        return error;
    }
    for (const d::InstrumentId instrument : config_.instruments) {
        const market_data::MarketStateResult snapshot = market_.snapshot(instrument);
        if (!snapshot.has_value()) {
            if (latches(snapshot.error())) {
                return market_failure(snapshot.error(), now);
            }
            continue;  // NO_DATA: nothing to judge yet.
        }
        bump(summary_.market_states);
        collector_.observe(snapshot.value());
        if (trading_.reachable_state() == State::SHADOW &&
            snapshot.value().age() > config_.stale_halt_age) {
            fail_closed(d::FailClosedCause::MARKET_DATA_INVALID, now);
            return ShadowError::FAIL_CLOSED;
        }
    }
    return std::nullopt;
}

std::optional<ShadowError>
ShadowRunner::reconcile(const std::optional<reconciliation::StateView>& external) noexcept
{
    if (!started_) {
        return ShadowError::NOT_STARTED;
    }
    if (trading_.reachable_state() != State::RECONCILING || !reconciliation_) {
        return ShadowError::WRONG_STATE;
    }
    const d::Timestamp now = clock_.now();
    try {
        if (const auto error = check_time(now)) {
            return error;
        }
        // Nothing is ever sent: no orders and flat positions.
        const reconciliation::StateView internal{config_.identity.runner, now, {}, {}};
        const reconciliation::ReconciliationOutcome outcome =
            reconciliation_->reconcile(internal, external);
        if (outcome.has_value()) {
            collector_.observe(outcome.result());
            const auto payload = reconciliation::encode_reconciliation_result(outcome.result());
            if (!payload) {
                bump(summary_.internal_failures);
                fail_closed(d::FailClosedCause::RECONCILIATION_MISMATCH, now);
                return ShadowError::RESOURCE_EXHAUSTED;
            }
            if (!append(audit::JournalEntry{now, config_.identity.runner,
                                            d::AuditEventType::RECONCILIATION_RESULT, *payload})) {
                fail_closed(d::FailClosedCause::JOURNAL_WRITE_FAILURE, now);
                return ShadowError::JOURNAL_FAILED;
            }
        }
        const auto input =
            reconciliation::trading_input_for(outcome, trading_.reachable_state(), now);
        if (input) {
            if (input->event == d::TradingEvent::FAIL_CLOSED_TRIGGER && input->cause) {
                fail_closed(*input->cause, now);
            } else {
                apply(*input);
            }
        }
        const bool matched = outcome.has_value() &&
                             outcome.result().status() == d::ReconciliationStatus::MATCH &&
                             trading_.reconciliation_matched();
        return matched ? std::nullopt : std::optional<ShadowError>{ShadowError::FAIL_CLOSED};
    } catch (...) {
        bump(summary_.internal_failures);
        fail_closed(d::FailClosedCause::KILL_SWITCH, now);
        return ShadowError::RESOURCE_EXHAUSTED;
    }
}

std::optional<ShadowError> ShadowRunner::human_enable(d::OperatorId operator_id) noexcept
{
    if (!started_) {
        return ShadowError::NOT_STARTED;
    }
    if (!operator_id.is_valid()) {
        return ShadowError::INVALID_OPERATOR;
    }
    if (trading_.reachable_state() != State::RECONCILING || !trading_.reconciliation_matched() ||
        kill_switch_active()) {
        return ShadowError::WRONG_STATE;
    }
    const d::Timestamp now = clock_.now();
    if (const auto error = check_time(now)) {
        return error;
    }
    // SHADOW is the only mode this runner ever requests.
    apply(d::TradingInput::mode_request(d::TradingEvent::HUMAN_ENABLE, operator_id,
                                        d::GlobalTradingState::SHADOW, now));
    return trading_.reachable_state() == State::SHADOW
               ? std::nullopt
               : std::optional<ShadowError>{ShadowError::FAIL_CLOSED};
}

std::optional<ShadowError> ShadowRunner::operator_kill(d::OperatorId operator_id,
                                                       std::string_view reason) noexcept
{
    if (!started_ || !kill_switch_) {
        return ShadowError::NOT_STARTED;
    }
    // Never refused (kill-switch-and-recovery.md section 1).
    const kill_switch::ActivationReport report =
        kill_switch_->activate_by_operator(operator_id, reason, trading_);
    collector_.observe(report.transition);
    bump(summary_.operator_kills);
    if (report.journal_failure) {
        bump(summary_.journal_failures);
    }
    if (report.internal_failure) {
        bump(summary_.internal_failures);
    }
    return std::nullopt;
}

void ShadowRunner::apply(const d::TradingInput& input) noexcept
{
    const d::TradingTransition transition = trading_.apply(input);
    collector_.observe(transition);
    if (!journal_transition(transition)) {
        fail_closed(d::FailClosedCause::JOURNAL_WRITE_FAILURE, input.at);
    }
}

void ShadowRunner::fail_closed(d::FailClosedCause cause, d::Timestamp now) noexcept
{
    // Already failed closed: a second trigger has no row in HALTED, and
    // DISABLED is left only by a restart.
    if (halted_or_disabled()) {
        return;
    }
    bump(summary_.fail_closed_activations);
    if (kill_switch_) {
        const kill_switch::ActivationReport report =
            kill_switch_->activate_on_trigger(cause, trading_);
        collector_.observe(report.transition);
        if (report.journal_failure) {
            bump(summary_.journal_failures);
        }
        if (report.internal_failure) {
            bump(summary_.internal_failures);
        }
        return;
    }
    // Before start() has created the kill switch.
    const d::TradingTransition transition = trading_.apply(d::TradingInput::trigger(cause, now));
    collector_.observe(transition);
    (void)journal_transition(transition);
}

bool ShadowRunner::append(const audit::JournalResult<audit::JournalEntry>& entry) noexcept
{
    if (!entry.has_value() || !journal_.append(entry.value()).has_value()) {
        bump(summary_.journal_failures);
        return false;
    }
    bump(summary_.records_written);
    return true;
}

bool ShadowRunner::journal_transition(const d::TradingTransition& transition) noexcept
{
    try {
        auto payload = kill_switch::encode_trading_transition(transition);
        if (!payload) {
            bump(summary_.internal_failures);
            return false;
        }
        return append(audit::JournalEntry{transition.input.at, config_.identity.runner,
                                          d::AuditEventType::TRADING_STATE_TRANSITION,
                                          std::move(*payload)});
    } catch (...) {
        bump(summary_.internal_failures);
        return false;
    }
}

std::optional<d::ContractHeader> ShadowRunner::next_header(d::Timestamp now) noexcept
{
    const auto id = take(next_contract_);
    if (!id) {
        return std::nullopt;
    }
    const auto header = d::ContractHeader::create(d::ContractId{*id}, config_.identity.runner,
                                                  d::SequenceNumber{*id}, now);
    if (!header.has_value()) {
        return std::nullopt;
    }
    return header.value();
}

// ---------------------------------------------------------------------------
// Report
// ---------------------------------------------------------------------------

std::optional<std::string> ShadowRunner::report() const noexcept
{
    try {
        std::string out = "# SHADOW rehearsal report (TPLAT-042)\n";
        out += "trading_state ";
        out += d::to_string(trading_.state());
        out += '\n';
        add_line(out, "kill_switch_active", kill_switch_active() ? 1u : 0u);
        add_line(out, "submits", submits());
        add_line(out, "cancels", cancels());
        const ShadowSummary& s = summary_;
        add_line(out, "market_events", s.market_events);
        add_line(out, "market_events_applied", s.market_events_applied);
        add_line(out, "market_events_refused", s.market_events_refused);
        add_line(out, "market_states", s.market_states);
        add_line(out, "intents_proposed", s.intents_proposed);
        add_line(out, "proposals_invalid", s.proposals_invalid);
        add_line(out, "evaluations", s.evaluations);
        add_line(out, "approvals", s.approvals);
        add_line(out, "rejections", s.rejections);
        add_line(out, "evaluation_failures", s.evaluation_failures);
        add_line(out, "requests_withheld", s.requests_withheld);
        for (std::size_t i = 0; i < d::all_rejection_codes.size(); ++i) {
            out += "rejections_by_primary_code{code=\"";
            out += d::to_string(d::all_rejection_codes[i]);
            out += "\"} ";
            out += std::to_string(s.rejections_by_primary_code[i]);
            out += '\n';
        }
        add_line(out, "fail_closed_activations", s.fail_closed_activations);
        add_line(out, "operator_kills", s.operator_kills);
        add_line(out, "records_written", s.records_written);
        add_line(out, "journal_failures", s.journal_failures);
        add_line(out, "internal_failures", s.internal_failures);

        out += "# decisions\n";
        for (const ShadowDecision& decision : decisions_) {
            out += "decision intent=" + std::to_string(decision.intent.value());
            out += " instrument=" + std::to_string(decision.instrument.value());
            out += " side=";
            out += d::to_string(decision.side);
            out += " quantity=" + std::to_string(decision.quantity.value());
            out += " order_type=";
            out += d::to_string(decision.order_type);
            out += " limit_units=";
            out += decision.limit_price ? std::to_string(decision.limit_price->units()) : "-";
            out += " state=";
            out += d::to_string(decision.trading_state);
            out += " status=";
            out += rms::to_string(decision.status);
            out += " primary=";
            out += decision.primary_code ? std::string{d::to_string(*decision.primary_code)} : "-";
            out += " secondary=";
            if (decision.secondary_codes.empty()) {
                out += "-";
            }
            for (std::size_t i = 0; i < decision.secondary_codes.size(); ++i) {
                if (i > 0) {
                    out += ',';
                }
                out += d::to_string(decision.secondary_codes[i]);
            }
            out += " at=" + std::to_string(decision.evaluated_at.nanoseconds_since_epoch());
            out += " withheld_client_order_id=";
            out += decision.withheld_client_order_id
                       ? std::to_string(decision.withheld_client_order_id->value())
                       : "-";
            out += '\n';
        }

        out += "# observability\n";
        const std::optional<std::string> metrics = collector_.snapshot();
        if (!metrics) {
            return std::nullopt;
        }
        out += *metrics;
        return out;
    } catch (...) {
        return std::nullopt;
    }
}

}  // namespace trading_platform::shadow
