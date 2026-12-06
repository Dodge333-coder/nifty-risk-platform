// Offline composition root (TPLAT-064). See
// include/trading_platform/runner/platform_runner.hpp for the rules.

#include <trading_platform/adapters/http_transport_port.hpp>
#include <trading_platform/adapters/simulated_matcher.hpp>
#include <trading_platform/adapters/socketio_transport_port.hpp>
#include <trading_platform/adapters/xts_rest_translator.hpp>
#include <trading_platform/adapters/xts_socketio_translator.hpp>
#include <trading_platform/audit/journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/execution/execution_port.hpp>
#include <trading_platform/kill_switch/kill_switch.hpp>
#include <trading_platform/market_data/market_data_port.hpp>
#include <trading_platform/observability/observability.hpp>
#include <trading_platform/orchestration/orchestration.hpp>
#include <trading_platform/reconciliation/reconciliation_engine.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/rms/risk_engine.hpp>
#include <trading_platform/runner/platform_runner.hpp>
#include <trading_platform/sandbox/synthetic_xts_v2.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::runner {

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

bool is_trading(State s) noexcept { return s == State::PAPER || s == State::SHADOW; }

// Net filled quantity of an order, signed (long positive).
std::optional<std::int64_t> signed_fill(const d::OrderStateMachine& order) noexcept
{
    const std::int64_t filled = order.cumulative_filled().value();
    return order.terms().side() == d::Side::BUY ? filled : -filled;
}

// a + b, or nullopt on overflow.
std::optional<std::int64_t> add(std::int64_t a, std::int64_t b) noexcept
{
    if ((b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) ||
        (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b)) {
        return std::nullopt;
    }
    return a + b;
}

void add_line(std::string& out, std::string_view name, std::uint64_t value)
{
    out += name;
    out += ' ';
    out += std::to_string(value);
    out += '\n';
}

void add_text(std::string& out, std::string_view name, std::string_view value)
{
    out += name;
    out += ' ';
    out += value;
    out += '\n';
}

}  // namespace

// ---------------------------------------------------------------------------
// The SHADOW port (Gate 0 C4)
// ---------------------------------------------------------------------------

// Execution port for SHADOW: there is no venue. Every call is refused with
// VENUE_UNREACHABLE and counted; advance_to() returns no events. It is
// declared here, not in the header, so that no production header adds an
// execution-port declaration (execution_port_test counts them).
class RefusingExecutionPort final : public execution::ExecutionPort {
  public:
    RefusingExecutionPort() noexcept = default;

    [[nodiscard]] std::optional<execution::ExecutionError>
    submit(const d::ExecutionRequest& /*request*/) noexcept override
    {
        bump(calls_);
        return execution::ExecutionError::VENUE_UNREACHABLE;
    }

    [[nodiscard]] std::optional<execution::ExecutionError>
    request_cancel(d::OrderId /*client_order_id*/) noexcept override
    {
        bump(calls_);
        return execution::ExecutionError::VENUE_UNREACHABLE;
    }

    [[nodiscard]] execution::EventBatch advance_to(d::Timestamp /*now*/) noexcept override
    {
        try {
            return execution::EventBatch{std::vector<d::OrderEvent>{}};
        } catch (...) {
            return execution::EventBatch{execution::ExecutionError::RESOURCE_EXHAUSTED};
        }
    }

    std::uint64_t calls() const noexcept { return calls_; }

  private:
    std::uint64_t calls_ = 0;
};

// ---------------------------------------------------------------------------
// PlatformRunner
// ---------------------------------------------------------------------------

void PlatformRunner::EmergencyForwarder::record_emergency(
    const kill_switch::EmergencyRecord& record) noexcept
{
    next_->record_emergency(record);
    collector_->observe_emergency_record(record.type, record.at);
}

PlatformRunner::PlatformRunner(RunnerConfig config, audit::JournalWriter& journal,
                               const d::Clock& clock, market_data::MarketDataPort& market,
                               kill_switch::SecondarySink& secondary,
                               adapters::HttpTransportPort& rest_transport,
                               adapters::SocketIoTransportPort& stream_transport) noexcept
    : config_{std::move(config)}, journal_{journal}, clock_{clock}, market_{market},
      rest_transport_{rest_transport}, stream_transport_{stream_transport},
      trading_{d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, clock.now())},
      collector_{config_.observability, &alerts_}, secondary_{secondary, collector_}
{
}

PlatformRunner::~PlatformRunner() = default;

bool PlatformRunner::kill_switch_active() const noexcept
{
    return kill_switch_.has_value() && kill_switch_->is_active();
}

std::optional<d::KillSwitchEpoch> PlatformRunner::kill_switch_epoch() const noexcept
{
    if (!kill_switch_) {
        return std::nullopt;
    }
    return kill_switch_->epoch();
}

std::optional<d::FailClosedCause> PlatformRunner::kill_switch_cause() const noexcept
{
    if (!kill_switch_) {
        return std::nullopt;
    }
    return kill_switch_->cause();
}

const orchestration::OrchestrationEngine* PlatformRunner::engine() const noexcept
{
    return engine_ ? &*engine_ : nullptr;
}

const sandbox::SyntheticXtsV2* PlatformRunner::venue() const noexcept
{
    return venue_ ? &*venue_ : nullptr;
}

std::uint64_t PlatformRunner::refused_venue_calls() const noexcept
{
    return refusing_ ? refusing_->calls() : 0u;
}

bool PlatformRunner::halted_or_disabled() const noexcept
{
    const State s = trading_.reachable_state();
    return s == State::HALTED || s == State::DISABLED;
}

bool PlatformRunner::validate_config() const noexcept
{
    const RunnerIdentity& id = config_.identity;
    const d::ProducerId producers[] = {
        id.runner,        id.config, id.kill_switch, id.rms.producer, id.reconciliation.producer,
        id.venue.producer};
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
    if (!id.orchestration.is_valid() || !id.first_contract_id.is_valid() ||
        !id.first_intent_id.is_valid() || !id.first_kill_switch_epoch.is_valid() ||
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
           config_.max_clock_forward_jump.nanoseconds() > 0 && config_.probe.max_stream_frames > 0u;
}

std::optional<RunnerError> PlatformRunner::start() noexcept
{
    if (started_) {
        return RunnerError::ALREADY_STARTED;
    }
    started_ = true;
    const d::Timestamp now = clock_.now();
    try {
        if (!validate_config()) {
            return fail_start(d::TradingEvent::BOOT_FAILED, RunnerError::INVALID_CONFIG, now);
        }
        time_ = d::TimeReliabilityMonitor::create(config_.max_clock_forward_jump);
        if (!time_) {
            return fail_start(d::TradingEvent::BOOT_FAILED, RunnerError::INVALID_CONFIG, now);
        }
        (void)time_->observe(now);
        next_contract_ = config_.identity.first_contract_id.value();
        next_intent_ = config_.identity.first_intent_id.value();

        if (const auto error = load_config(now)) {
            return error;
        }
        if (const auto error = build_components(now)) {
            return error;
        }
        apply(d::TradingInput::signal(d::TradingEvent::CONFIG_LOADED, now));
        if (trading_.reachable_state() != State::SELF_TEST) {
            return RunnerError::FAIL_CLOSED;
        }
        return run_self_tests(now);
    } catch (...) {
        bump(summary_.internal_failures);
        fail_closed(d::FailClosedCause::KILL_SWITCH, now);
        return RunnerError::RESOURCE_EXHAUSTED;
    }
}

std::optional<RunnerError> PlatformRunner::fail_start(d::TradingEvent event, RunnerError error,
                                                      d::Timestamp now) noexcept
{
    apply(d::TradingInput::signal(event, now));
    return error;
}

std::optional<RunnerError> PlatformRunner::load_config(d::Timestamp now) noexcept
{
    const auto boot_failed = [&](RunnerError error) {
        return fail_start(d::TradingEvent::BOOT_FAILED, error, now);
    };
    try {
        const RunnerIdentity& id = config_.identity;
        const auto text_sha = rms::config_text_sha256(config_.risk_config_text);
        if (!text_sha) {
            return boot_failed(RunnerError::CONFIG_REJECTED);
        }
        const auto parsed = rms::parse_risk_config(config_.risk_config_text, config_.approval);
        const auto validation = rms::config_lifecycle_record(
            audit::ConfigLifecycleStage::VALIDATION, *text_sha, config_.approval, parsed);
        if (!validation) {
            bump(summary_.internal_failures);
            return boot_failed(RunnerError::RESOURCE_EXHAUSTED);
        }
        if (!append(audit::config_lifecycle_entry(*validation, now, id.config))) {
            return boot_failed(RunnerError::JOURNAL_FAILED);
        }
        if (!parsed.has_value()) {
            return boot_failed(RunnerError::CONFIG_REJECTED);
        }
        auto activated = rms::activate_risk_config(parsed.value(), now);
        const auto activation = rms::config_lifecycle_record(
            audit::ConfigLifecycleStage::ACTIVATION, *text_sha, config_.approval, activated);
        if (!activation) {
            bump(summary_.internal_failures);
            return boot_failed(RunnerError::RESOURCE_EXHAUSTED);
        }
        if (!append(audit::config_lifecycle_entry(*activation, now, id.config))) {
            return boot_failed(RunnerError::JOURNAL_FAILED);
        }
        if (!activated.has_value()) {
            return boot_failed(RunnerError::CONFIG_REJECTED);
        }
        loaded_ = std::move(activated).value();
        // The two offline modes only; every other mode is refused at boot.
        if (!loaded_->config.mode || !is_trading(*loaded_->config.mode)) {
            return boot_failed(RunnerError::CONFIG_REJECTED);
        }
        mode_ = *loaded_->config.mode;
        rms_.emplace(journal_, clock_, loaded_->config, loaded_->record, id.rms);
        if (rms_->config_error().has_value()) {
            return boot_failed(RunnerError::CONFIG_REJECTED);
        }
        return std::nullopt;
    } catch (...) {
        bump(summary_.internal_failures);
        return boot_failed(RunnerError::RESOURCE_EXHAUSTED);
    }
}

std::optional<RunnerError> PlatformRunner::build_components(d::Timestamp now) noexcept
{
    const auto boot_failed = [&](RunnerError error) {
        return fail_start(d::TradingEvent::BOOT_FAILED, error, now);
    };
    try {
        const RunnerIdentity& id = config_.identity;
        execution::ExecutionPort* port = nullptr;
        if (mode_ == State::PAPER) {
            auto created = sandbox::SyntheticXtsV2::create(clock_, id.venue, config_.venue_fixture);
            auto* sandbox_venue = std::get_if<sandbox::SyntheticXtsV2>(&created);
            if (sandbox_venue == nullptr) {
                return boot_failed(RunnerError::CONFIG_REJECTED);
            }
            venue_.emplace(std::move(*sandbox_venue));
            port = &*venue_;
        } else {
            refusing_ = std::make_unique<RefusingExecutionPort>();
            port = refusing_.get();
        }
        auto kill = kill_switch::KillSwitchController::create(
            journal_, *port, secondary_, clock_, id.kill_switch, id.first_kill_switch_epoch);
        auto recon = reconciliation::ReconciliationEngine::create(clock_, id.reconciliation,
                                                                  config_.reconciliation_policy);
        if (!kill || !recon) {
            return boot_failed(RunnerError::INVALID_CONFIG);
        }
        kill_switch_.emplace(std::move(*kill));
        reconciliation_.emplace(std::move(*recon));
        if (venue_) {
            auto engine = orchestration::OrchestrationEngine::create(
                config_.orchestration, config_.orchestration_approval, journal_, *venue_, *venue_,
                *kill_switch_, trading_, clock_, id.orchestration);
            if (!engine) {
                return boot_failed(RunnerError::CONFIG_REJECTED);
            }
            engine_.emplace(std::move(*engine));
        }
        return std::nullopt;
    } catch (...) {
        bump(summary_.internal_failures);
        return boot_failed(RunnerError::RESOURCE_EXHAUSTED);
    }
}

std::optional<RunnerError> PlatformRunner::run_self_tests(d::Timestamp now) noexcept
{
    const auto record = [&](SelfTest test, bool passed) {
        self_tests_.results[static_cast<std::size_t>(test)] = passed;
        return passed;
    };
    bool passed = record(SelfTest::JOURNAL_WRITABLE, !journal_.halted()) &&
                  record(SelfTest::LATCH_CLEAR, !kill_switch_active());
    if (passed) {
        bool subscribed = true;
        for (const d::InstrumentId instrument : config_.instruments) {
            if (market_.subscribe(instrument).has_value()) {
                subscribed = false;
            } else {
                warm_[instrument.value()] = false;
            }
        }
        passed = record(SelfTest::INSTRUMENTS_SUBSCRIBED, subscribed);
    }
    if (passed) {
        const bool venue_ready = venue_ ? (!venue_->failed() && venue_->matcher().connected() &&
                                           engine_ && engine_->available())
                                        : refusing_ != nullptr;
        passed = record(SelfTest::VENUE_READY, venue_ready);
    }
    if (passed) {
        passed = record(SelfTest::XTS_REST_ROUND_TRIP, rest_round_trip());
    }
    if (passed) {
        passed = record(SelfTest::XTS_STREAM_ROUND_TRIP, stream_round_trip());
    }
    if (!passed) {
        return fail_start(d::TradingEvent::SELF_TEST_FAILED, RunnerError::SELF_TEST_FAILED, now);
    }
    apply(d::TradingInput::signal(d::TradingEvent::SELF_TESTS_PASSED, now));
    return trading_.reachable_state() == State::DATA_WARMUP
               ? std::nullopt
               : std::optional<RunnerError>{RunnerError::FAIL_CLOSED};
}

// Session login, then an order book query, each through the injected HTTP
// transport and back through the translator. No order is placed.
bool PlatformRunner::rest_round_trip() noexcept
{
    try {
        const auto created = adapters::XtsRestTranslator::create(config_.probe.rest, clock_);
        if (!created.has_value()) {
            return false;
        }
        adapters::XtsRestTranslator translator = created.value();
        const auto login =
            translator.session_request(config_.probe.app_key, config_.probe.secret_key);
        if (!login.has_value()) {
            return false;
        }
        const auto session = translator.parse_session_response(rest_transport_.send(login.value()));
        if (!session.has_value()) {
            return false;
        }
        const auto book_request = translator.order_book_request(session.value());
        if (!book_request.has_value()) {
            return false;
        }
        const auto book =
            translator.parse_order_book_response(rest_transport_.send(book_request.value()));
        return book.has_value() && !translator.failed();
    } catch (...) {
        return false;
    }
}

// The stream subscription, then every pending frame (at most
// max_stream_frames) through the translator: the stream must be CONNECTED
// with no gap and no order event (nothing has been sent yet). The
// connection is closed afterwards.
bool PlatformRunner::stream_round_trip() noexcept
{
    try {
        const auto created = adapters::XtsSocketIoTranslator::create(config_.probe.stream, clock_);
        if (!created.has_value()) {
            return false;
        }
        adapters::XtsSocketIoTranslator translator = created.value();
        const auto subscription = translator.subscription(config_.probe.stream_token);
        if (!subscription.has_value()) {
            return false;
        }
        if (stream_transport_.open(subscription.value()) != adapters::SocketIoOpenStatus::STARTED) {
            return false;
        }
        bool clean = true;
        for (std::uint32_t i = 0; i < config_.probe.max_stream_frames; ++i) {
            const std::optional<adapters::SocketIoFrame> frame = stream_transport_.poll();
            if (!frame) {
                break;
            }
            const adapters::FrameTranslation t = translator.translate(*frame);
            if (t.outcome != adapters::FrameOutcome::NO_EVENT) {
                clean = false;
                break;
            }
        }
        const bool connected = translator.connected() && !translator.failed();
        stream_transport_.close();
        return clean && connected;
    } catch (...) {
        stream_transport_.close();
        return false;
    }
}

std::optional<RunnerError> PlatformRunner::check_time(d::Timestamp now) noexcept
{
    if (!time_) {
        return std::nullopt;
    }
    if (time_->observe(now) != d::TimeHealth::RELIABLE && !halted_or_disabled()) {
        fail_closed(d::FailClosedCause::TIME_UNRELIABLE, now);
        return RunnerError::FAIL_CLOSED;
    }
    return std::nullopt;
}

std::optional<RunnerError> PlatformRunner::market_failure(market_data::MarketDataError error,
                                                          d::Timestamp now) noexcept
{
    if (!latches(error)) {
        return RunnerError::MARKET_DATA_REFUSED;
    }
    if (!halted_or_disabled()) {
        fail_closed(d::FailClosedCause::MARKET_DATA_INVALID, now);
    }
    return RunnerError::FAIL_CLOSED;
}

std::optional<RunnerError> PlatformRunner::on_market_event(const d::MarketEvent& event) noexcept
{
    if (!started_) {
        return RunnerError::NOT_STARTED;
    }
    const State entry = trading_.reachable_state();
    if (entry == State::BOOT || entry == State::SELF_TEST || entry == State::DISABLED) {
        return RunnerError::WRONG_STATE;
    }
    const d::Timestamp now = clock_.now();
    if (const auto error = check_time(now)) {
        return error;
    }
    bump(summary_.market_events);
    collector_.observe(event);
    if (const auto refused = market_.on_event(event)) {
        bump(summary_.market_events_refused);
        return market_failure(*refused, now);
    }
    return std::nullopt;
}

std::optional<RunnerError> PlatformRunner::warm_up(const d::MarketState& state,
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
               : std::optional<RunnerError>{RunnerError::FAIL_CLOSED};
}

std::optional<RunnerError> PlatformRunner::heartbeat() noexcept
{
    if (!started_) {
        return RunnerError::NOT_STARTED;
    }
    const State entry = trading_.reachable_state();
    if (entry == State::BOOT || entry == State::SELF_TEST || entry == State::DISABLED) {
        return RunnerError::WRONG_STATE;
    }
    const d::Timestamp now = clock_.now();
    if (const auto error = check_time(now)) {
        return error;
    }
    bump(summary_.heartbeats);
    try {
        for (const d::InstrumentId instrument : config_.instruments) {
            const market_data::MarketStateResult snapshot = market_.snapshot(instrument);
            if (!snapshot.has_value()) {
                if (latches(snapshot.error())) {
                    return market_failure(snapshot.error(), now);
                }
                // NO_DATA: nothing to judge yet; in PAPER or SHADOW an
                // instrument without data is not tradable, so fail closed.
                if (is_trading(trading_.reachable_state())) {
                    fail_closed(d::FailClosedCause::MARKET_DATA_INVALID, now);
                    return RunnerError::FAIL_CLOSED;
                }
                continue;
            }
            const d::MarketState& state = snapshot.value();
            bump(summary_.market_states);
            collector_.observe(state);
            if (const auto price = state.last_valid_price()) {
                marks_.insert_or_assign(instrument.value(), *price);
            }
            const State s = trading_.reachable_state();
            if (s == State::DATA_WARMUP) {
                if (const auto error = warm_up(state, now)) {
                    return error;
                }
            } else if (is_trading(s) &&
                       (state.age() > config_.stale_halt_age || !state.validity().all_valid())) {
                // Stale, out of sequence (a feed gap or disconnect), invalid,
                // or crossed: fail closed (section 3).
                fail_closed(d::FailClosedCause::MARKET_DATA_INVALID, now);
                return RunnerError::FAIL_CLOSED;
            }
        }
    } catch (...) {
        bump(summary_.internal_failures);
        fail_closed(d::FailClosedCause::KILL_SWITCH, now);
        return RunnerError::RESOURCE_EXHAUSTED;
    }
    return poll_engine();
}

std::optional<RunnerError> PlatformRunner::poll_engine() noexcept
{
    if (!engine_) {
        return std::nullopt;
    }
    const State before = trading_.reachable_state();
    (void)engine_->poll();
    // The engine raises its own causes through the kill switch (header
    // comment).
    observe_engine();
    if (!halted_or_disabled() || before == State::HALTED || before == State::DISABLED) {
        return std::nullopt;
    }
    return RunnerError::FAIL_CLOSED;
}

std::optional<reconciliation::StateView> PlatformRunner::internal_view(d::Timestamp now)
{
    reconciliation::StateView view{config_.identity.runner, now, {}, {}};
    if (!engine_) {
        return view;  // SHADOW: nothing is ever sent, so no order and no position.
    }
    std::map<std::uint64_t, std::int64_t> net;
    for (const d::OrderId id : engine_->order_ids()) {
        const d::OrderStateMachine* order = engine_->order(id);
        if (order == nullptr) {
            return std::nullopt;
        }
        view.orders.push_back(reconciliation::OrderRecord{
            id, order->terms().instrument(), order->terms().side(), order->ordered_quantity(),
            order->state(), order->cumulative_filled()});
        const auto fill = signed_fill(*order);
        const auto sum = fill ? add(net[order->terms().instrument().value()], *fill) : std::nullopt;
        if (!sum) {
            return std::nullopt;
        }
        net[order->terms().instrument().value()] = *sum;
    }
    if (engine_->order_count() != view.orders.size()) {
        return std::nullopt;  // order_ids() ran out of memory.
    }
    for (const auto& [instrument, quantity] : net) {
        const auto header = next_header(now);
        if (!header) {
            return std::nullopt;
        }
        const auto position = d::PositionSnapshot::create(
            *header, d::InstrumentId{instrument}, d::PositionSource::INTERNAL,
            d::Quantity{quantity}, 0u, d::Money::from_units(0), d::Money::from_units(0), now);
        if (!position.has_value()) {
            return std::nullopt;
        }
        view.positions.push_back(position.value());
    }
    return view;
}

std::optional<reconciliation::StateView> PlatformRunner::external_view(d::Timestamp now)
{
    if (!venue_) {
        // SHADOW: the refusing port is the venue; it holds no order and no
        // position.
        return reconciliation::StateView{config_.identity.venue.producer, now, {}, {}};
    }
    auto answer = venue_->query_venue();
    const auto* venue_view = std::get_if<adapters::VenueView>(&answer);
    if (venue_view == nullptr) {
        return std::nullopt;  // RECONCILIATION_UNAVAILABLE.
    }
    reconciliation::StateView view{config_.identity.venue.producer, venue_view->as_of, {}, {}};
    for (const adapters::VenueOrder& o : venue_view->orders) {
        view.orders.push_back(reconciliation::OrderRecord{o.client_order_id, o.instrument, o.side,
                                                          o.ordered, o.state, o.filled});
    }
    for (const adapters::VenuePosition& p : venue_view->positions) {
        const auto header = next_header(now);
        if (!header) {
            return std::nullopt;
        }
        const auto position = d::PositionSnapshot::create(
            *header, p.instrument, d::PositionSource::EXTERNAL, p.net, 0u, d::Money::from_units(0),
            d::Money::from_units(0), venue_view->as_of);
        if (!position.has_value()) {
            return std::nullopt;
        }
        view.positions.push_back(position.value());
    }
    return view;
}

std::optional<RunnerError> PlatformRunner::reconcile() noexcept
{
    if (!started_) {
        return RunnerError::NOT_STARTED;
    }
    if (trading_.reachable_state() != State::RECONCILING || !reconciliation_) {
        return RunnerError::WRONG_STATE;
    }
    const d::Timestamp now = clock_.now();
    try {
        if (const auto error = check_time(now)) {
            return error;
        }
        bump(summary_.reconciliations);
        (void)poll_engine();
        if (trading_.reachable_state() != State::RECONCILING) {
            return RunnerError::FAIL_CLOSED;
        }
        const std::optional<reconciliation::StateView> internal = internal_view(now);
        if (!internal) {
            bump(summary_.internal_failures);
            fail_closed(d::FailClosedCause::RECONCILIATION_MISMATCH, now);
            return RunnerError::RESOURCE_EXHAUSTED;
        }
        const std::optional<reconciliation::StateView> external = external_view(now);
        const reconciliation::ReconciliationOutcome outcome =
            reconciliation_->reconcile(*internal, external);
        if (outcome.has_value()) {
            collector_.observe(outcome.result());
            const auto payload = reconciliation::encode_reconciliation_result(outcome.result());
            if (!payload) {
                bump(summary_.internal_failures);
                fail_closed(d::FailClosedCause::RECONCILIATION_MISMATCH, now);
                return RunnerError::RESOURCE_EXHAUSTED;
            }
            if (!append(audit::JournalEntry{now, config_.identity.runner,
                                            d::AuditEventType::RECONCILIATION_RESULT, *payload})) {
                fail_closed(d::FailClosedCause::JOURNAL_WRITE_FAILURE, now);
                return RunnerError::JOURNAL_FAILED;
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
        return matched ? std::nullopt : std::optional<RunnerError>{RunnerError::FAIL_CLOSED};
    } catch (...) {
        bump(summary_.internal_failures);
        fail_closed(d::FailClosedCause::RECONCILIATION_MISMATCH, now);
        return RunnerError::RESOURCE_EXHAUSTED;
    }
}

std::optional<RunnerError> PlatformRunner::evaluate_intent(d::InstrumentId instrument,
                                                           const IntentProposal& proposal) noexcept
{
    if (!started_ || !rms_ || !time_) {
        return RunnerError::NOT_STARTED;
    }
    const State s = trading_.reachable_state();
    if (!is_trading(s) && s != State::HALTED) {
        return RunnerError::WRONG_STATE;
    }
    const d::Timestamp now = clock_.now();
    if (const auto error = check_time(now)) {
        return error;
    }
    bump(summary_.intents);
    try {
        const market_data::MarketStateResult snapshot = market_.snapshot(instrument);
        if (!snapshot.has_value()) {
            if (latches(snapshot.error())) {
                return market_failure(snapshot.error(), now);
            }
            bump(summary_.proposals_invalid);
            return RunnerError::MARKET_DATA_REFUSED;
        }
        bump(summary_.market_states);
        collector_.observe(snapshot.value());
        if (const auto price = snapshot.value().last_valid_price()) {
            marks_.insert_or_assign(instrument.value(), *price);
        }
        return evaluate(instrument, proposal, snapshot.value(), now);
    } catch (...) {
        bump(summary_.internal_failures);
        fail_closed(d::FailClosedCause::KILL_SWITCH, now);
        return RunnerError::RESOURCE_EXHAUSTED;
    }
}

std::optional<RunnerError> PlatformRunner::evaluate(d::InstrumentId instrument,
                                                    const IntentProposal& proposal,
                                                    const d::MarketState& state,
                                                    d::Timestamp now) noexcept
{
    try {
        const auto terms = d::OrderTerms::create(instrument, proposal.strategy, proposal.side,
                                                 proposal.quantity, proposal.order_type,
                                                 proposal.limit_price, proposal.time_in_force);
        if (!terms.has_value()) {
            bump(summary_.proposals_invalid);
            return RunnerError::WRONG_STATE;
        }

        // The orders the engine holds (PAPER; none in SHADOW): working
        // quantities in this instrument, open orders, live IDs, positions, and
        // exposure valued at the last valid price of each instrument.
        std::int64_t working_buy = 0;
        std::int64_t working_sell = 0;
        std::uint32_t open_orders = 0;
        std::vector<d::OrderId> live;
        std::map<std::uint64_t, std::int64_t> net;
        std::map<std::uint64_t, std::int64_t> working_net;
        std::map<std::uint64_t, std::int64_t> working_gross;
        std::uint32_t unresolved = 0;
        if (engine_) {
            unresolved = engine_->unresolved_count();
            for (const d::OrderId id : engine_->order_ids()) {
                const d::OrderStateMachine* order = engine_->order(id);
                if (order == nullptr) {
                    continue;
                }
                const std::uint64_t key = order->terms().instrument().value();
                const auto fill = signed_fill(*order);
                const auto sum = fill ? add(net[key], *fill) : std::nullopt;
                if (!sum) {
                    return RunnerError::EXPOSURE_UNKNOWN;
                }
                net[key] = *sum;
                if (d::is_terminal(order->state())) {
                    continue;
                }
                ++open_orders;
                live.push_back(id);
                const std::int64_t remaining = order->remaining_quantity().value();
                const bool buy = order->terms().side() == d::Side::BUY;
                const auto w = add(working_net[key], buy ? remaining : -remaining);
                const auto g = add(working_gross[key], remaining);
                if (!w || !g) {
                    return RunnerError::EXPOSURE_UNKNOWN;
                }
                working_net[key] = *w;
                working_gross[key] = *g;
                if (order->terms().instrument() == instrument) {
                    const auto total = add(buy ? working_buy : working_sell, remaining);
                    if (!total) {
                        return RunnerError::EXPOSURE_UNKNOWN;
                    }
                    (buy ? working_buy : working_sell) = *total;
                }
            }
        }
        std::int64_t gross_units = 0;
        std::int64_t net_units = 0;
        std::map<std::uint64_t, std::int64_t> instruments_seen = net;
        for (const auto& [key, quantity] : working_gross) {
            instruments_seen.try_emplace(key, 0);
        }
        for (const auto& [key, position] : instruments_seen) {
            const std::int64_t wg = working_gross.count(key) ? working_gross.at(key) : 0;
            const std::int64_t wn = working_net.count(key) ? working_net.at(key) : 0;
            const auto exposure_gross = add(position < 0 ? -position : position, wg);
            const auto exposure_net = add(position, wn);
            if (!exposure_gross || !exposure_net) {
                return RunnerError::EXPOSURE_UNKNOWN;
            }
            if (*exposure_gross == 0 && *exposure_net == 0) {
                continue;
            }
            const auto mark = marks_.find(key);
            if (mark == marks_.end()) {
                return RunnerError::EXPOSURE_UNKNOWN;
            }
            const auto g = d::checked_notional(mark->second, d::Quantity{*exposure_gross});
            const auto n = d::checked_notional(mark->second, d::Quantity{*exposure_net});
            const auto gross_sum = g ? add(gross_units, g->units()) : std::nullopt;
            const auto net_sum = n ? add(net_units, n->units()) : std::nullopt;
            if (!gross_sum || !net_sum) {
                return RunnerError::EXPOSURE_UNKNOWN;
            }
            gross_units = *gross_sum;
            net_units = *net_sum;
        }

        const auto intent_header = next_header(now);
        const auto position_header = next_header(now);
        const auto intent_id = take(next_intent_);
        if (!intent_header || !position_header || !intent_id) {
            fail_closed(d::FailClosedCause::KILL_SWITCH, now);
            return RunnerError::IDENTITY_EXHAUSTED;
        }
        const auto intent =
            d::OrderIntent::create(*intent_header, d::IntentId{*intent_id}, terms.value());
        std::uint32_t open_here = 0;
        for (const d::OrderId id : live) {
            const d::OrderStateMachine* order = engine_ ? engine_->order(id) : nullptr;
            if (order != nullptr && order->terms().instrument() == instrument) {
                ++open_here;
            }
        }
        const std::int64_t net_here =
            net.count(instrument.value()) ? net.at(instrument.value()) : 0;
        const auto position = d::PositionSnapshot::create(
            *position_header, instrument, d::PositionSource::INTERNAL, d::Quantity{net_here},
            open_here, d::Money::from_units(0), d::Money::from_units(0), now);
        if (!intent.has_value() || !position.has_value()) {
            bump(summary_.proposals_invalid);
            return RunnerError::WRONG_STATE;
        }

        const bool venue_healthy = !venue_ || (venue_->matcher().connected() && !venue_->failed() &&
                                               engine_ && engine_->available());
        const rms::ExecutionHealth health =
            venue_healthy ? rms::ExecutionHealth::HEALTHY : rms::ExecutionHealth::DISCONNECTED;
        const audit::RiskEvaluationInputRecord input{
            trading_.reachable_state(),
            intent.value(),
            state,
            position.value(),
            d::Quantity{working_buy},
            d::Quantity{working_sell},
            open_orders,
            unresolved,
            live,
            d::Money::from_units(gross_units),
            d::Money::from_units(net_units),
            d::Money::from_units(0),
            d::Money::from_units(0),
            config_.margin ? std::optional<audit::MarginRecord>{audit::MarginRecord{
                                 config_.margin->available, config_.margin->required}}
                           : std::nullopt,
            kill_switch_active(),
            kill_switch_ ? kill_switch_->epoch() : d::KillSwitchEpoch{0},
            static_cast<std::uint8_t>(health),
            time_->status(),
        };
        // Journaled before RMS appends its decision (INV-02 replay).
        if (!append(audit::risk_evaluation_input_entry(input, now, config_.identity.runner))) {
            fail_closed(d::FailClosedCause::JOURNAL_WRITE_FAILURE, now);
            return RunnerError::JOURNAL_FAILED;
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
            health,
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
        std::optional<d::RejectionCode> primary;
        if (result.decision) {
            collector_.observe(*result.decision);
            primary = result.decision->primary_code();
            if (primary) {
                if (const auto index = code_index(*primary)) {
                    bump(summary_.rejections_by_primary_code[*index]);
                }
            }
        }
        IntentRecord record{input.intent.intent_id(),
                            instrument,
                            d::to_global(input.trading_state),
                            result.status,
                            primary,
                            now,
                            std::nullopt,
                            std::nullopt,
                            false};
        if (result.request) {
            record.client_order_id = result.request->client_order_id();
            if (engine_) {
                const orchestration::SendRequestResult sent =
                    engine_->send_request(*result.request);
                observe_engine();
                record.send_status = sent.status;
                bump(sent.status == orchestration::SendRequestStatus::SENT
                         ? summary_.requests_sent
                         : summary_.requests_not_sent);
            } else {
                // SHADOW: the request is withheld here and never passed on.
                record.withheld = true;
                bump(summary_.requests_withheld);
            }
        }
        intents_.push_back(record);
        if (result.fail_closed && !halted_or_disabled()) {
            fail_closed(*result.fail_closed, now);
            return RunnerError::FAIL_CLOSED;
        }
        return halted_or_disabled() && is_trading(input.trading_state)
                   ? std::optional<RunnerError>{RunnerError::FAIL_CLOSED}
                   : std::nullopt;
    } catch (...) {
        bump(summary_.internal_failures);
        fail_closed(d::FailClosedCause::KILL_SWITCH, now);
        return RunnerError::RESOURCE_EXHAUSTED;
    }
}

std::optional<RunnerError>
PlatformRunner::script_venue_order(d::OrderId client_order_id,
                                   sandbox::XtsOrderScript script) noexcept
{
    if (!venue_) {
        return RunnerError::VENUE_UNAVAILABLE;
    }
    if (venue_->script_order(client_order_id, std::move(script)).has_value()) {
        return RunnerError::VENUE_UNAVAILABLE;
    }
    return std::nullopt;
}

std::optional<RunnerError> PlatformRunner::venue_disconnected() noexcept
{
    if (!venue_ || !engine_) {
        return RunnerError::VENUE_UNAVAILABLE;
    }
    if (venue_->disconnect().has_value()) {
        return RunnerError::VENUE_UNAVAILABLE;
    }
    // Every non-terminal order takes DISCONNECT; the engine fails closed
    // (EXECUTION_DISCONNECT) while trading.
    const State before = trading_.reachable_state();
    engine_->on_disconnect();
    observe_engine();
    return is_trading(before) && halted_or_disabled()
               ? std::optional<RunnerError>{RunnerError::FAIL_CLOSED}
               : std::nullopt;
}

std::optional<RunnerError> PlatformRunner::venue_reconnected() noexcept
{
    if (!venue_) {
        return RunnerError::VENUE_UNAVAILABLE;
    }
    return venue_->reconnect().has_value()
               ? std::optional<RunnerError>{RunnerError::VENUE_UNAVAILABLE}
               : std::nullopt;
}

// ---------------------------------------------------------------------------
// Operator-control plane (OperatorConsole only)
// ---------------------------------------------------------------------------

std::optional<RunnerError> PlatformRunner::operator_halt(d::OperatorId operator_id,
                                                         std::string_view reason) noexcept
{
    if (!started_ || !kill_switch_) {
        return RunnerError::NOT_STARTED;
    }
    // Never refused (kill-switch-and-recovery.md section 1; Gate 0 C1: cause
    // KILL_SWITCH, source OPERATOR_COMMAND).
    const kill_switch::ActivationReport report =
        kill_switch_->activate_by_operator(operator_id, reason, trading_);
    bump(summary_.operator_halts);
    after_activation(report);
    return std::nullopt;
}

std::optional<RunnerError>
PlatformRunner::reset_latch(const kill_switch::OperatorAuthority& authority,
                            std::string_view reason) noexcept
{
    if (!started_ || !kill_switch_) {
        return RunnerError::NOT_STARTED;
    }
    // Step one (operator-procedures.md section 6 item 4): journaled before the
    // latch clears; the trading state stays HALTED.
    if (kill_switch_->reset(authority, reason, trading_).has_value()) {
        return RunnerError::KILL_SWITCH_REFUSED;
    }
    bump(summary_.latch_resets);
    return std::nullopt;
}

std::optional<RunnerError> PlatformRunner::operator_recovery(d::OperatorId operator_id) noexcept
{
    if (!started_ || !kill_switch_) {
        return RunnerError::NOT_STARTED;
    }
    if (!operator_id.is_valid()) {
        return RunnerError::INVALID_OPERATOR;
    }
    if (trading_.reachable_state() != State::HALTED) {
        return RunnerError::WRONG_STATE;
    }
    const d::Timestamp now = clock_.now();
    if (const auto error = check_time(now)) {
        return error;
    }
    // Step two (item 5): HALTED -> RECONCILING. While the latch is set the
    // input says the cause is not cleared and the machine refuses it
    // (CAUSE_NOT_CLEARED), staying HALTED.
    apply(kill_switch_->recovery_input(operator_id));
    bump(summary_.recoveries);
    return trading_.reachable_state() == State::RECONCILING
               ? std::nullopt
               : std::optional<RunnerError>{RunnerError::FAIL_CLOSED};
}

std::optional<RunnerError> PlatformRunner::human_enable(d::OperatorId operator_id,
                                                        d::GlobalTradingState mode) noexcept
{
    if (!started_ || !mode_) {
        return RunnerError::NOT_STARTED;
    }
    if (!operator_id.is_valid()) {
        return RunnerError::INVALID_OPERATOR;
    }
    const bool future = d::is_future_unauthorized(mode);
    if (!future && mode != d::to_global(*mode_)) {
        return RunnerError::MODE_NOT_CONFIGURED;
    }
    const d::Timestamp now = clock_.now();
    if (const auto error = check_time(now)) {
        return error;
    }
    // Applied in every state, so that an enable before MATCH, an enable from
    // HALTED (before the reset and recovery), and any request for a future
    // mode are refused by the state machine and fail closed, journaled.
    apply(d::TradingInput::mode_request(d::TradingEvent::HUMAN_ENABLE, operator_id, mode, now));
    bump(summary_.enables);
    return !future && trading_.state() == mode
               ? std::nullopt
               : std::optional<RunnerError>{RunnerError::FAIL_CLOSED};
}

std::optional<RunnerError> PlatformRunner::hard_stop(d::OperatorId operator_id) noexcept
{
    if (!started_) {
        return RunnerError::NOT_STARTED;
    }
    if (!operator_id.is_valid()) {
        return RunnerError::INVALID_OPERATOR;
    }
    const d::Timestamp now = clock_.now();
    apply(d::TradingInput::operator_action(d::TradingEvent::OPERATOR_HARD_STOP, operator_id, now));
    return trading_.reachable_state() == State::DISABLED
               ? std::nullopt
               : std::optional<RunnerError>{RunnerError::WRONG_STATE};
}

// ---------------------------------------------------------------------------
// Transitions and the journal
// ---------------------------------------------------------------------------

void PlatformRunner::apply(const d::TradingInput& input) noexcept
{
    const d::TradingTransition transition = trading_.apply(input);
    collector_.observe(transition);
    if (!journal_transition(transition)) {
        fail_closed(d::FailClosedCause::JOURNAL_WRITE_FAILURE, input.at);
    }
}

void PlatformRunner::fail_closed(d::FailClosedCause cause, d::Timestamp now) noexcept
{
    // Already failed closed: a second trigger has no row in HALTED, and
    // DISABLED is left only by a restart.
    if (halted_or_disabled()) {
        return;
    }
    bump(summary_.fail_closed_activations);
    if (kill_switch_) {
        after_activation(kill_switch_->activate_on_trigger(cause, trading_));
        return;
    }
    // Before start() has created the kill switch.
    const d::TradingTransition transition = trading_.apply(d::TradingInput::trigger(cause, now));
    collector_.observe(transition);
    (void)journal_transition(transition);
}

void PlatformRunner::after_activation(const kill_switch::ActivationReport& report) noexcept
{
    observe_activation(report);
    // PAPER: the cancels the kill switch sent go to the order state machines
    // (in-flight orders take SEND_OUTCOME_UNKNOWN and are queried).
    if (engine_) {
        engine_->apply_cancel_summary(report.cancels);
        observe_engine();
    }
}

void PlatformRunner::observe_activation(const kill_switch::ActivationReport& report) noexcept
{
    collector_.observe(report.transition);
    if (report.journal_failure) {
        bump(summary_.journal_failures);
    }
    if (report.internal_failure) {
        bump(summary_.internal_failures);
    }
}

void PlatformRunner::observe_engine() noexcept
{
    if (!engine_) {
        return;
    }
    // The engine has applied the activation's cancel summary itself.
    if (const auto report = engine_->take_activation()) {
        observe_activation(*report);
    }
}

bool PlatformRunner::append(const audit::JournalResult<audit::JournalEntry>& entry) noexcept
{
    if (!entry.has_value() || !journal_.append(entry.value()).has_value()) {
        bump(summary_.journal_failures);
        return false;
    }
    bump(summary_.records_written);
    return true;
}

bool PlatformRunner::journal_transition(const d::TradingTransition& transition) noexcept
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

std::optional<d::ContractHeader> PlatformRunner::next_header(d::Timestamp now) noexcept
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
// Status report
// ---------------------------------------------------------------------------

std::optional<std::string> PlatformRunner::status_report() const noexcept
{
    try {
        std::string out = "# platform status (TPLAT-064)\n";
        add_text(out, "trading_state", d::to_string(trading_.state()));
        add_text(out, "mode", mode_ ? d::to_string(d::to_global(*mode_)) : "-");
        add_line(out, "reconciliation_matched", trading_.reconciliation_matched() ? 1u : 0u);
        add_line(out, "kill_switch_active", kill_switch_active() ? 1u : 0u);
        add_line(out, "kill_switch_epoch", kill_switch_ ? kill_switch_->epoch().value() : 0u);
        add_text(out, "kill_switch_cause",
                 kill_switch_ && kill_switch_->cause() ? d::to_string(*kill_switch_->cause())
                                                       : "-");
        out += "# reachable states (no LIMITED_LIVE or LIVE)\n";
        for (const State s : d::all_reachable_trading_states) {
            add_text(out, "reachable_state", d::to_string(d::to_global(s)));
        }
        out += "# self-tests\n";
        for (std::size_t i = 0; i < self_test_count; ++i) {
            const auto& r = self_tests_.results[i];
            out += "self_test{name=\"";
            out += to_string(static_cast<SelfTest>(i));
            out += "\"} ";
            out += r ? (*r ? "PASS" : "FAIL") : "NOT_RUN";
            out += '\n';
        }
        out += "# runner\n";
        const RunnerSummary& s = summary_;
        add_line(out, "market_events", s.market_events);
        add_line(out, "market_events_refused", s.market_events_refused);
        add_line(out, "heartbeats", s.heartbeats);
        add_line(out, "market_states", s.market_states);
        add_line(out, "intents", s.intents);
        add_line(out, "proposals_invalid", s.proposals_invalid);
        add_line(out, "evaluations", s.evaluations);
        add_line(out, "approvals", s.approvals);
        add_line(out, "rejections", s.rejections);
        add_line(out, "evaluation_failures", s.evaluation_failures);
        add_line(out, "requests_sent", s.requests_sent);
        add_line(out, "requests_not_sent", s.requests_not_sent);
        add_line(out, "requests_withheld", s.requests_withheld);
        for (std::size_t i = 0; i < d::all_rejection_codes.size(); ++i) {
            out += "rejections_by_primary_code{code=\"";
            out += d::to_string(d::all_rejection_codes[i]);
            out += "\"} ";
            out += std::to_string(s.rejections_by_primary_code[i]);
            out += '\n';
        }
        add_line(out, "reconciliations", s.reconciliations);
        add_line(out, "fail_closed_activations", s.fail_closed_activations);
        add_line(out, "operator_halts", s.operator_halts);
        add_line(out, "latch_resets", s.latch_resets);
        add_line(out, "recoveries", s.recoveries);
        add_line(out, "enables", s.enables);
        add_line(out, "records_written", s.records_written);
        add_line(out, "journal_failures", s.journal_failures);
        add_line(out, "internal_failures", s.internal_failures);
        add_line(out, "refused_venue_calls", refused_venue_calls());
        if (engine_) {
            const orchestration::EngineCounters& c = engine_->counters();
            add_line(out, "engine_orders", engine_->order_count());
            add_line(out, "engine_unresolved", engine_->unresolved_count());
            add_line(out, "engine_events_applied", c.events_applied);
            add_line(out, "engine_cancels_sent", c.cancels_sent);
            add_line(out, "engine_fail_closed_triggers", c.fail_closed_triggers);
        }
        out += "# intents\n";
        for (const IntentRecord& r : intents_) {
            out += "intent id=" + std::to_string(r.intent.value());
            out += " instrument=" + std::to_string(r.instrument.value());
            out += " state=";
            out += d::to_string(r.trading_state);
            out += " status=";
            out += rms::to_string(r.status);
            out += " primary=";
            out += r.primary_code ? std::string{d::to_string(*r.primary_code)} : "-";
            out += " client_order_id=";
            out += r.client_order_id ? std::to_string(r.client_order_id->value()) : "-";
            out += " send=";
            out += r.send_status ? std::string{orchestration::to_string(*r.send_status)}
                                 : (r.withheld ? "WITHHELD" : "-");
            out += " at=" + std::to_string(r.evaluated_at.nanoseconds_since_epoch());
            out += '\n';
        }
        out += "# alerts\n";
        for (const observability::Alert& a : alerts_.alerts()) {
            out += "alert kind=";
            out += observability::to_string(a.kind);
            out += " severity=";
            out += observability::to_string(a.severity);
            out += " at=" + std::to_string(a.at.nanoseconds_since_epoch());
            out += " state=";
            out += a.trading_state ? d::to_string(*a.trading_state) : "-";
            out += " cause=";
            out += a.cause ? d::to_string(*a.cause) : "-";
            out += '\n';
        }
        add_line(out, "alerts_dropped", alerts_.dropped());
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

}  // namespace trading_platform::runner
