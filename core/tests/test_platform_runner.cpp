// Tests for the offline composition root and operator console (TPLAT-064;
// ADR-0004 E2 and E2-A1; Gate 0 rulings C1-C7; operator-procedures.md
// sections 2, 5, and 6): the composition wiring (risk config, RMS, kill
// switch, orchestration engine with the synthetic XTS v2 sandbox in PAPER,
// the refusing port in SHADOW, recorded and DhanHQ market-data ports,
// reconciliation, observability); the start-up path BOOT -> SELF_TEST ->
// DATA_WARMUP -> RECONCILING (MATCH) -> HUMAN_ENABLE -> PAPER / SHADOW; the
// six self-tests, including the XTS REST and Socket.IO translation round
// trips through in-memory mock transports, and each one failing closed to
// DISABLED; a PAPER order through RMS, the kill-switch gate, and the sandbox,
// filled and reconciled; zero sends in SHADOW; the operator status query
// (state, latch, rejection histogram, alerts, snapshot) and its determinism;
// the emergency halt (cause KILL_SWITCH, source OPERATOR_COMMAND, journaled);
// the two-step recovery walk-through of DRYRUN-043-01 step 5 in SHADOW with
// operator 7001 and in PAPER, with every refusal (enable before the reset,
// recovery before the reset, enable before MATCH, a zero operator, an empty
// reason, a second reset, a mode not configured, and LIVE) failing closed;
// fail-closed handling of stale data, a feed gap (DhanHQ disconnect), a clock
// jump, and a journal failure; engine-halt latch parity (TPLAT-068 ruling,
// option (a)): EXECUTION_DISCONNECT, ORDER_STATE_UNKNOWN, and
// INVALID_ORDER_TRANSITION raised by the orchestration engine each set the
// latch through the kill switch and are recovered by the same two steps,
// with every refusal; start-up refusals; the
// console session (scripted mode) and its transcript; the DRYRUN-043-01
// human walk-through pack (TPLAT-070): both scripts of operator-procedures.md
// section 8 run through the console and match the documented transcripts and
// status checks, and the sign-off rows stay empty; the ADR-0004 Addendum 1
// and runbook updates; the TPLAT-066 pre-live prerequisite rows
// (066-071, with 065 still BLOCKED) and their track document; ADR-0005, the
// out-of-tree live transport harness record (TPLAT-071); and source scans (no
// network library or header, no ambient time, no assert; the console is the
// only OperatorConsole definition and the only OperatorAuthority::grant
// caller; no execution-port declaration in the runner headers; the ADR-0005
// tree boundary: no submodule, no outside CMake source, and no network
// header, linker pragma, or dynamic library load under include/ or src/).
// Self-contained and offline; no external test framework.
//
// Usage: platform_runner_test <repository root>
// The repository root is used only to read sources and documents. Time comes
// only from a ManualClock; every config, credential, host, and path is a
// synthetic placeholder; transports are in-memory mocks; the test writes no
// files. Checks are runtime code and are unaffected by NDEBUG (ADR-0002
// decision 7).

#include <trading_platform/adapters/dhan_feed_transport_port.hpp>
#include <trading_platform/adapters/dhan_market_data_adapter.hpp>
#include <trading_platform/adapters/http_transport_port.hpp>
#include <trading_platform/adapters/recorded_market_data.hpp>
#include <trading_platform/adapters/simulated_matcher.hpp>
#include <trading_platform/adapters/socketio_transport_port.hpp>
#include <trading_platform/adapters/xts_rest_translator.hpp>
#include <trading_platform/adapters/xts_socketio_translator.hpp>
#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/memory_journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/kill_switch/kill_switch.hpp>
#include <trading_platform/market_data/market_data_port.hpp>
#include <trading_platform/observability/observability.hpp>
#include <trading_platform/orchestration/orchestration.hpp>
#include <trading_platform/reconciliation/reconciliation_engine.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/rms/risk_config.hpp>
#include <trading_platform/rms/risk_engine.hpp>
#include <trading_platform/runner/operator_console.hpp>
#include <trading_platform/runner/platform_runner.hpp>
#include <trading_platform/sandbox/synthetic_xts_v2.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace ad = trading_platform::adapters;
namespace a = trading_platform::audit;
namespace d = trading_platform::domain;
namespace ks = trading_platform::kill_switch;
namespace obs = trading_platform::observability;
namespace orc = trading_platform::orchestration;
namespace r = trading_platform::rms;
namespace rc = trading_platform::reconciliation;
namespace rn = trading_platform::runner;
namespace sb = trading_platform::sandbox;

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
    }
}

using RE = rn::RunnerError;
using State = d::ReachableTradingState;
using G = d::GlobalTradingState;
using Cause = d::FailClosedCause;
using AT = d::AuditEventType;
using Code = d::RejectionCode;
using ST = rn::SelfTest;

std::optional<RE> none() { return std::nullopt; }
std::optional<RE> err(RE e) { return e; }

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

bool contains(const std::string& text, std::string_view needle)
{
    return text.find(needle) != std::string::npos;
}

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// The operator actions are private: only the console reaches them.
template <typename T>
concept can_enable = requires(T& t) { t.human_enable(d::OperatorId{1}, G::PAPER); };
template <typename T>
concept can_halt = requires(T& t) { t.operator_halt(d::OperatorId{1}, "x"); };
template <typename T>
concept can_reset = requires(T& t, const ks::OperatorAuthority& a) { t.reset_latch(a, "x"); };
template <typename T>
concept can_recover = requires(T& t) { t.operator_recovery(d::OperatorId{1}); };
template <typename T>
concept can_stop = requires(T& t) { t.hard_stop(d::OperatorId{1}); };
static_assert(!can_enable<rn::PlatformRunner> && !can_halt<rn::PlatformRunner> &&
              !can_reset<rn::PlatformRunner> && !can_recover<rn::PlatformRunner> &&
              !can_stop<rn::PlatformRunner>);
// No authority can be made outside the console.
static_assert(!std::is_default_constructible_v<ks::OperatorAuthority>);
static_assert(!std::is_constructible_v<ks::OperatorAuthority, d::OperatorId>);
// One runner per composition: no copies or moves (components keep references).
static_assert(!std::is_copy_constructible_v<rn::PlatformRunner> &&
              !std::is_move_constructible_v<rn::PlatformRunner>);
static_assert(noexcept(std::declval<rn::PlatformRunner&>().start()));
static_assert(noexcept(std::declval<rn::PlatformRunner&>().heartbeat()));
static_assert(noexcept(std::declval<rn::PlatformRunner&>().reconcile()));
static_assert(noexcept(std::declval<const rn::PlatformRunner&>().status_report()));
static_assert(noexcept(std::declval<ks::OperatorConsole&>().emergency_halt(d::OperatorId{1}, "x")));
static_assert(noexcept(std::declval<ks::OperatorConsole&>().reset_latch(d::OperatorId{1}, "x")));
static_assert(noexcept(std::declval<ks::OperatorConsole&>().request_recovery(d::OperatorId{1})));
static_assert(noexcept(std::declval<ks::OperatorConsole&>().human_enable(d::OperatorId{1},
                                                                         G::PAPER)));
static_assert(noexcept(std::declval<rn::ConsoleSession&>().execute("status")));
// The trading state machine is exposed read-only.
static_assert(
    std::is_same_v<decltype(std::declval<const rn::PlatformRunner&>().trading_state_machine()),
                   const d::TradingStateMachine&>);
// Reported numbers never move.
static_assert(static_cast<int>(RE::NOT_STARTED) == 0 && static_cast<int>(RE::FAIL_CLOSED) == 10 &&
              static_cast<int>(RE::EXPOSURE_UNKNOWN) == 16 && rn::runner_error_count == 17);
static_assert(static_cast<int>(ST::JOURNAL_WRITABLE) == 0 &&
              static_cast<int>(ST::XTS_STREAM_ROUND_TRIP) == 5 && rn::self_test_count == 6);
// No reachable state is a future mode (zero live path).
constexpr bool no_live_state()
{
    for (const State s : d::all_reachable_trading_states) {
        if (d::is_future_unauthorized(d::to_global(s))) {
            return false;
        }
    }
    return true;
}
static_assert(no_live_state());

// ---------------------------------------------------------------------------
// Synthetic fixtures (placeholder values only)
// ---------------------------------------------------------------------------

constexpr std::int64_t millisecond = 1'000'000;
constexpr std::int64_t second = 1'000 * millisecond;
constexpr std::int64_t minute = 60 * second;
constexpr std::int64_t hour = 60 * minute;
constexpr std::int64_t day_start = 1'767'571'200 * second;  // 2026-01-05T00:00:00Z
constexpr std::int64_t approval_time = day_start + 2 * hour;
constexpr std::int64_t effective_time = day_start + 3 * hour;
constexpr std::int64_t boot_time = day_start + 3 * hour + 35 * minute;

constexpr std::uint64_t first_client_order_id = 90'000;
constexpr d::OperatorId shadow_operator{7'001};
constexpr d::OperatorId paper_operator{31};
constexpr d::ProducerId runner_producer{21};
constexpr d::ProducerId kill_producer{23};
constexpr d::ProducerId venue_producer{28};

r::RiskConfig base_config(State mode)
{
    r::RiskConfig c;
    c.version = d::ConfigVersion::create("RISK-RUNNER-64");
    c.schema_version = 1u;
    c.mode = mode;
    c.effective_from = d::Timestamp{effective_time};
    c.change_record_id = r::ChangeRecordId::create("CR-2026-0640");
    c.allowed_modes = std::vector<State>{mode};
    c.allowed_instruments =
        std::vector<d::InstrumentId>{d::InstrumentId{101}, d::InstrumentId{102}};
    c.allowed_strategies = std::vector<d::StrategyId>{d::StrategyId{5}};
    c.allowed_order_types = std::vector<d::OrderType>{d::OrderType::LIMIT, d::OrderType::MARKET};
    c.max_market_data_age = d::Duration{1'500 * millisecond};
    c.max_price_deviation_bps = 250u;
    c.min_order_quantity = d::Quantity{1};
    c.max_order_quantity = d::Quantity{1'000};
    c.lot_size = d::Quantity{1};
    c.max_order_notional = *d::Money::parse("50000.5");
    c.max_open_orders = 10u;
    c.max_orders_per_window = 3u;
    c.order_rate_window = d::Duration{1'000 * millisecond};
    c.max_position = d::Quantity{500};
    c.max_gross_exposure = *d::Money::parse("200000");
    c.max_net_exposure = *d::Money::parse("100000");
    c.max_daily_loss = *d::Money::parse("10000");
    c.max_drawdown = *d::Money::parse("20000");
    c.loss_breach_policy = r::LossBreachPolicy::REDUCE_ONLY;
    c.min_margin_buffer = *d::Money::parse("100.25");
    c.decision_ttl = d::Duration{5'000 * millisecond};
    c.checksum = r::compute_config_checksum(c);
    return c;
}

std::string hex(const d::Sha256Digest& digest)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (const std::uint8_t b : digest.bytes()) {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0Fu]);
    }
    return out;
}

std::string config_text(State mode)
{
    const std::string_view mode_text = mode == State::SHADOW ? "SHADOW" : "PAPER";
    std::string text = "# TPLAT-064 runner config; synthetic placeholder values only.\n";
    const std::pair<std::string_view, std::string> fields[] = {
        {"schema_version", "1"},
        {"config_version", "RISK-RUNNER-64"},
        {"checksum", hex(*base_config(mode).checksum)},
        {"mode", std::string{mode_text}},
        {"effective_from", "2026-01-05T03:00:00Z"},
        {"change_record_id", "CR-2026-0640"},
        {"allowed_modes", "[" + std::string{mode_text} + "]"},
        {"allowed_instruments", "[101, 102]"},
        {"allowed_strategies", "[5]"},
        {"allowed_order_types", "[LIMIT, MARKET]"},
        {"max_market_data_age_ms", "1500"},
        {"max_price_deviation_bps", "250"},
        {"min_order_quantity", "1"},
        {"max_order_quantity", "1000"},
        {"lot_size", "1"},
        {"max_order_notional", "50000.5"},
        {"max_open_orders", "10"},
        {"max_orders_per_window", "3"},
        {"order_rate_window_ms", "1000"},
        {"max_position", "500"},
        {"max_gross_exposure", "200000"},
        {"max_net_exposure", "100000"},
        {"max_daily_loss", "10000"},
        {"max_drawdown", "20000"},
        {"loss_breach_policy", "REDUCE_ONLY"},
        {"min_margin_buffer", "100.25"},
        {"decision_ttl_ms", "5000"},
    };
    for (const auto& [key, value] : fields) {
        text += std::string{key} + " = " + value + "\n";
    }
    return text;
}

r::ConfigApprovalRecord approval(State mode)
{
    const r::RiskConfig c = base_config(mode);
    return r::ConfigApprovalRecord{*c.version,
                                   *c.checksum,
                                   *c.change_record_id,
                                   *r::ApprovalIdentity::create("author-a"),
                                   *r::ApprovalIdentity::create("approver-b"),
                                   d::Timestamp{approval_time}};
}

orc::OrchestrationConfig windows()
{
    return orc::OrchestrationConfig{*d::ConfigVersion::create("ORCH-RUNNER-64"),
                                    d::Duration{5 * second},
                                    d::Duration{5 * second},
                                    d::Duration{2 * second},
                                    d::Duration{3 * second},
                                    d::Duration{1 * second},
                                    3u,
                                    64u};
}

ad::XtsRestConfig rest_config()
{
    ad::XtsRestConfig c;
    c.base_uri = "https://venue.xts-synthetic.test";
    c.session_path = "/synthetic-session";
    c.place_order_path = "/synthetic-place";
    c.cancel_order_path = "/synthetic-cancel";
    c.order_book_path = "/synthetic-book";
    c.session_source = "SRC_SYNTH";
    c.exchange_segment = "SEG_SYNTH";
    c.product_type = "PROD_SYNTH";
    c.order_identifier_prefix = "TP";
    c.order_identifier_max_length = 30;
    c.instruments = {ad::XtsInstrumentMapping{d::InstrumentId{101}, 424'242},
                     ad::XtsInstrumentMapping{d::InstrumentId{102}, 515'151}};
    c.max_body_bytes = 64 * 1024;
    return c;
}

rn::RunnerConfig runner_config(State mode)
{
    return rn::RunnerConfig{
        {d::InstrumentId{101}, d::InstrumentId{102}},
        config_text(mode),
        approval(mode),
        r::MarginView{*d::Money::parse("1000000"), *d::Money::parse("100")},
        d::Duration{120 * second},
        d::Duration{hour},
        rc::ReconciliationPolicy{d::Duration{5 * second}},
        *obs::ObservabilityConfig::create(d::Duration{30 * second}, d::Duration{90 * second}),
        windows(),
        d::ConfigRecord{windows().version, orc::config_checksum(windows())},
        sb::XtsFixture{d::Duration{0}, sb::RateLimitMode::NONE, 0u, d::Duration{0},
                       sb::FillIdMode::PER_FILL, sb::QueryMode::AUTHORITATIVE, d::Duration{0},
                       sb::CancelMode::CONFIRM},
        rn::TranslationProbe{rest_config(), *ad::XtsAppKey::create("<synthetic-app-key>"),
                             *ad::XtsSecretKey::create("<synthetic-app-pass>"),
                             ad::XtsSocketIoConfig{"/synthetic-interactive",
                                                   "synthetic-order-event", "synthetic-trade-event",
                                                   "TP", d::ProducerId{60}, d::SequenceNumber{1},
                                                   d::Duration{30 * second}, 64 * 1024,
                                                   d::Duration{19'800 * second}},
                             *ad::XtsSocketIoSessionToken::create("<synthetic-stream-token>"), 8u},
        rn::RunnerIdentity{
            runner_producer,
            d::ProducerId{22},
            kill_producer,
            runner_producer,
            d::ContractId{500'000},
            d::IntentId{1},
            d::KillSwitchEpoch{1},
            r::EngineIdentity{d::ProducerId{24}, d::ContractId{1'000'000}, d::SequenceNumber{1},
                              d::RiskDecisionId{70'000}, d::OrderId{first_client_order_id}},
            rc::EngineIdentity{d::ProducerId{25}, d::ContractId{2'000'000}, d::SequenceNumber{1}},
            ad::SimulatedMatcherIdentity{venue_producer, d::ContractId{3'000'000},
                                         d::SequenceNumber{1}},
        },
    };
}

std::string success_object(const std::string& result)
{
    return R"({"type":"success","result":)" + result + "}";
}

// In-memory HTTP transport: answers the login and the order book by
// operation (or fails as told) and records each request. Opens nothing.
class MockHttpTransport final : public ad::HttpTransportPort {
  public:
    enum class Mode { OK, NOT_SENT, BAD_LOGIN, BAD_BOOK };

    explicit MockHttpTransport(Mode mode = Mode::OK) : mode_{mode} {}

    [[nodiscard]] ad::HttpResult send(const ad::HttpRequest& request) noexcept override
    {
        operations_.push_back(request.operation);
        if (mode_ == Mode::NOT_SENT) {
            return ad::TransportFailure::NOT_SENT;
        }
        if (request.operation == ad::xts_operation::session) {
            return ad::HttpResponse{200,
                                    {},
                                    mode_ == Mode::BAD_LOGIN
                                        ? std::string{R"({"type":"error","result":{}})"}
                                        : success_object(R"({"token":"<synthetic-session>"})")};
        }
        if (request.operation == ad::xts_operation::order_book) {
            return ad::HttpResponse{
                200, {}, mode_ == Mode::BAD_BOOK ? std::string{"[1"} : success_object("[]")};
        }
        return ad::TransportFailure::OUTCOME_UNKNOWN;
    }

    const std::vector<std::string>& operations() const noexcept { return operations_; }

  private:
    Mode mode_;
    std::vector<std::string> operations_;
};

// In-memory Socket.IO transport: delivers the given frames after open().
class MockStreamTransport final : public ad::SocketIoTransportPort {
  public:
    explicit MockStreamTransport(std::vector<ad::SocketIoFrame> frames = {connected()},
                                 bool refuse = false)
        : frames_{std::move(frames)}, refuse_{refuse}
    {
    }

    static ad::SocketIoFrame connected() { return {ad::SocketIoFrameKind::CONNECTED, {}, {}}; }
    static ad::SocketIoFrame heartbeat() { return {ad::SocketIoFrameKind::HEARTBEAT, {}, {}}; }
    static ad::SocketIoFrame disconnected()
    {
        return {ad::SocketIoFrameKind::DISCONNECTED, {}, {}};
    }

    [[nodiscard]] ad::SocketIoOpenStatus open(const ad::SocketIoSubscription& s) noexcept override
    {
        subscription_ = s;
        ++opens_;
        if (refuse_) {
            return ad::SocketIoOpenStatus::NOT_STARTED;
        }
        pending_.assign(frames_.begin(), frames_.end());
        return ad::SocketIoOpenStatus::STARTED;
    }

    [[nodiscard]] std::optional<ad::SocketIoFrame> poll() noexcept override
    {
        if (pending_.empty()) {
            return std::nullopt;
        }
        ad::SocketIoFrame f = pending_.front();
        pending_.pop_front();
        return f;
    }

    void close() noexcept override { ++closes_; }

    int opens() const noexcept { return opens_; }
    int closes() const noexcept { return closes_; }
    const std::optional<ad::SocketIoSubscription>& subscription() const { return subscription_; }

  private:
    std::vector<ad::SocketIoFrame> frames_;
    bool refuse_;
    std::deque<ad::SocketIoFrame> pending_;
    std::optional<ad::SocketIoSubscription> subscription_;
    int opens_ = 0;
    int closes_ = 0;
};

class RecordingSecondarySink final : public ks::SecondarySink {
  public:
    void record_emergency(const ks::EmergencyRecord& record) noexcept override
    {
        records.push_back(record);
    }
    std::vector<ks::EmergencyRecord> records;
};

// One composition: journal, clock, recorded market data, mock transports,
// runner, console, and a session.
struct Rig {
    explicit Rig(State mode, MockHttpTransport::Mode http = MockHttpTransport::Mode::OK,
                 std::vector<ad::SocketIoFrame> frames = {MockStreamTransport::connected()},
                 std::optional<rn::RunnerConfig> custom = std::nullopt)
        : clock{d::Timestamp{boot_time}},
          market{*ad::RecordedMarketDataAdapter::create(
              clock,
              ad::RecordedMarketDataIdentity{d::ProducerId{26}, d::ContractId{4'000'000},
                                             d::SequenceNumber{1}},
              d::Duration{120 * second})},
          rest{http}, stream{std::move(frames)},
          runner{std::make_unique<rn::PlatformRunner>(custom ? std::move(*custom)
                                                             : runner_config(mode),
                                                      journal, clock, market, sink, rest, stream)},
          console{*runner},
          session{*runner, console, clock,
                  rn::SessionIdentity{d::ProducerId{27}, d::ContractId{6'000'000}}}
    {
    }

    void advance(std::int64_t ns) { check(clock.advance(d::Duration{ns}), "clock advances"); }

    // BID, ASK, TRADE for one instrument at the clock reading.
    void quote(std::uint64_t instrument, std::int64_t trade_units)
    {
        const std::int64_t prices[] = {trade_units - 500, trade_units + 500, trade_units};
        const d::MarketEventType types[] = {
            d::MarketEventType::BEST_BID, d::MarketEventType::BEST_ASK, d::MarketEventType::TRADE};
        for (int i = 0; i < 3; ++i) {
            const d::Timestamp now = clock.peek();
            ++event_id;
            const auto header = d::ContractHeader::create(
                d::ContractId{event_id}, d::ProducerId{29}, d::SequenceNumber{event_id}, now);
            const auto event =
                d::MarketEvent::create(header.value(), d::InstrumentId{instrument}, types[i],
                                       d::Price::from_units(prices[i]), d::Quantity{100}, now, now,
                                       d::SequenceNumber{++feed_sequence[instrument]});
            check(event.has_value() && !runner->on_market_event(event.value()).has_value(),
                  "market event applied");
        }
    }

    void quote_all()
    {
        quote(101, 1'000'000);  // 100.0000
        quote(102, 2'500'000);  // 250.0000
    }

    // BOOT -> ... -> mode (the start-up path of operator-procedures.md
    // section 2).
    void bring_up(d::OperatorId op)
    {
        check(runner->start() == none(), "bring-up: start");
        quote_all();
        check(runner->heartbeat() == none(), "bring-up: warm-up heartbeat");
        check(runner->trading_state() == G::RECONCILING, "bring-up: RECONCILING");
        check(console.reconcile() == none(), "bring-up: MATCH");
        const G mode = d::to_global(*runner->mode());
        check(console.human_enable(op, mode) == none(), "bring-up: HUMAN_ENABLE");
        check(runner->trading_state() == mode, "bring-up: trading");
    }

    std::vector<a::JournalRecord> records() const
    {
        const auto all = journal.read_all();
        check(all.has_value(), "journal reads back and verifies");
        return all.has_value() ? all.value() : std::vector<a::JournalRecord>{};
    }

    std::size_t count(AT type) const
    {
        std::size_t n = 0;
        for (const a::JournalRecord& rec : records()) {
            n += rec.type == type ? 1u : 0u;
        }
        return n;
    }

    // Trading transitions as journaled, in order.
    std::vector<d::TradingTransition> transitions() const
    {
        std::vector<d::TradingTransition> out;
        for (const a::JournalRecord& rec : records()) {
            if (rec.type == AT::TRADING_STATE_TRANSITION) {
                const auto t = ks::decode_trading_transition(rec.payload);
                check(t.has_value(), "transition record decodes");
                if (t) {
                    out.push_back(*t);
                }
            }
        }
        return out;
    }

    std::optional<d::TradingTransition> last_transition() const
    {
        const auto all = transitions();
        return all.empty() ? std::nullopt : std::optional<d::TradingTransition>{all.back()};
    }

    rn::IntentProposal limit(d::Side side, std::int64_t quantity, std::int64_t units) const
    {
        return rn::IntentProposal{d::StrategyId{5},
                                  side,
                                  d::Quantity{quantity},
                                  d::OrderType::LIMIT,
                                  d::Price::from_units(units),
                                  d::TimeInForce::DAY};
    }

    a::MemoryJournal journal;
    d::ManualClock clock;
    ad::RecordedMarketDataAdapter market;
    MockHttpTransport rest;
    MockStreamTransport stream;
    RecordingSecondarySink sink;
    std::unique_ptr<rn::PlatformRunner> runner;
    ks::OperatorConsole console;
    rn::ConsoleSession session;
    std::uint64_t event_id = 0;
    std::map<std::uint64_t, std::uint64_t> feed_sequence;
};

sb::XtsOrderScript ack_and_fill(std::int64_t quantity, std::int64_t units)
{
    sb::XtsOrderScript s;
    s.on_submit.push_back(ad::ScriptedEvent::signal(d::Duration{0}, d::OrderEventType::ACK));
    s.on_submit.push_back(
        ad::ScriptedEvent::fill(d::Duration{millisecond}, d::OrderEventType::FULL_FILL,
                                d::Quantity{quantity}, d::Price::from_units(units)));
    return s;
}

sb::XtsOrderScript ack_only()
{
    sb::XtsOrderScript s;
    s.on_submit.push_back(ad::ScriptedEvent::signal(d::Duration{0}, d::OrderEventType::ACK));
    return s;
}

// ---------------------------------------------------------------------------
// Composition and start-up
// ---------------------------------------------------------------------------

void test_startup_paper()
{
    Rig rig{State::PAPER};
    check(rig.runner->trading_state() == G::BOOT && !rig.runner->started(), "boot: BOOT");
    check(rig.runner->heartbeat() == err(RE::NOT_STARTED), "boot: heartbeat before start");
    check(rig.runner->reconcile() == err(RE::NOT_STARTED), "boot: reconcile before start");
    check(rig.console.reconcile() == err(RE::NOT_STARTED), "boot: console before start");

    check(rig.runner->start() == none(), "start: PAPER");
    check(rig.runner->start() == err(RE::ALREADY_STARTED), "start: twice refused");
    check(rig.runner->trading_state() == G::DATA_WARMUP, "start: DATA_WARMUP");
    check(rig.runner->mode() == std::optional<State>{State::PAPER}, "start: mode from the config");
    check(rig.runner->self_tests().passed(), "start: every self-test passed");
    check(rig.runner->venue() != nullptr && rig.runner->engine() != nullptr,
          "wiring: PAPER has the sandbox venue and the orchestration engine");
    check(rig.runner->refused_venue_calls() == 0u, "wiring: no refusing port in PAPER");
    check(rig.runner->kill_switch_epoch() ==
                  std::optional<d::KillSwitchEpoch>{d::KillSwitchEpoch{1}} &&
              !rig.runner->kill_switch_active(),
          "wiring: kill switch at the first epoch, clear");
    check(rig.runner->active_config().has_value(), "wiring: risk config active");
    check(rig.rest.operations() ==
              std::vector<std::string>{std::string{ad::xts_operation::session},
                                       std::string{ad::xts_operation::order_book}},
          "self-test: REST round trip is login then order book (no order placed)");
    check(rig.stream.opens() == 1 && rig.stream.closes() == 1,
          "self-test: stream opened and closed once");
    check(rig.stream.subscription() &&
              rig.stream.subscription()->namespace_name == "/synthetic-interactive",
          "self-test: stream subscription from the injected config");
    check(rig.count(AT::CONFIG_LIFECYCLE) == 2, "journal: config VALIDATION and ACTIVATION");

    // Warm-up needs every instrument.
    rig.quote(101, 1'000'000);
    check(rig.runner->heartbeat() == none() && rig.runner->trading_state() == G::DATA_WARMUP,
          "warm-up: one instrument is not enough");
    rig.quote(102, 2'500'000);
    check(rig.runner->heartbeat() == none() && rig.runner->trading_state() == G::RECONCILING,
          "warm-up: complete -> RECONCILING");
    check(!rig.runner->trading_state_machine().reconciliation_matched(), "no MATCH yet");
    check(rig.console.reconcile() == none() &&
              rig.runner->trading_state_machine().reconciliation_matched() &&
              rig.runner->trading_state() == G::RECONCILING,
          "reconcile: MATCH alone enables nothing");
    check(rig.count(AT::RECONCILIATION_RESULT) == 1, "journal: reconciliation result");
    check(rig.console.human_enable(paper_operator, G::PAPER) == none() &&
              rig.runner->trading_state() == G::PAPER,
          "enable: HUMAN_ENABLE -> PAPER");
    const auto t = rig.last_transition();
    check(t && t->input.event == d::TradingEvent::HUMAN_ENABLE &&
              t->input.operator_id == std::optional<d::OperatorId>{paper_operator} &&
              t->input.requested_mode == std::optional<G>{G::PAPER},
          "journal: HUMAN_ENABLE by the operator, requesting PAPER");
    const auto all = rig.transitions();
    const G path[] = {G::SELF_TEST, G::DATA_WARMUP, G::RECONCILING, G::RECONCILING, G::PAPER};
    bool path_ok = all.size() == std::size(path);
    for (std::size_t i = 0; path_ok && i < all.size(); ++i) {
        path_ok = all[i].to == path[i] && all[i].outcome == d::TradingTransitionOutcome::APPLIED;
    }
    check(path_ok, "journal: BOOT -> SELF_TEST -> DATA_WARMUP -> RECONCILING -> MATCH -> PAPER");
}

void test_startup_shadow_zero_sends()
{
    Rig rig{State::SHADOW};
    rig.bring_up(shadow_operator);
    check(rig.runner->venue() == nullptr && rig.runner->engine() == nullptr,
          "wiring: SHADOW has no venue and no engine");
    // An approved intent is withheld, never sent.
    check(rig.runner->evaluate_intent(d::InstrumentId{101},
                                      rig.limit(d::Side::BUY, 10, 1'000'000)) == none(),
          "shadow: intent evaluated");
    const auto& in = rig.runner->intents();
    check(in.size() == 1 && in[0].status == r::EvaluationStatus::APPROVED && in[0].withheld &&
              !in[0].send_status &&
              in[0].client_order_id == std::optional<d::OrderId>{d::OrderId{first_client_order_id}},
          "shadow: APPROVED and withheld");
    check(rig.runner->summary().requests_withheld == 1u &&
              rig.runner->summary().requests_sent == 0u,
          "shadow: counted withheld, none sent");
    // A halt cancels nothing: no working order exists.
    check(rig.console.emergency_halt(shadow_operator, "shadow drill") == none(), "shadow: halt");
    check(rig.runner->refused_venue_calls() == 0u, "shadow: the refusing port was never called");
    check(rig.count(AT::ORDER_EVENT) == 0u && rig.count(AT::EXECUTION_REQUEST) == 0u,
          "shadow: no order event or execution request journaled");
    check(rig.count(AT::RISK_EVALUATION_INPUT) == 1u && rig.count(AT::RISK_DECISION) == 1u,
          "shadow: evaluation input journaled before the decision");
}

// ---------------------------------------------------------------------------
// PAPER order flow through RMS, the gate, and the sandbox
// ---------------------------------------------------------------------------

void test_paper_order_flow()
{
    Rig rig{State::PAPER};
    rig.bring_up(paper_operator);
    check(rig.runner->script_venue_order(d::OrderId{first_client_order_id},
                                         ack_and_fill(10, 1'000'000)) == none(),
          "paper: venue scripted");
    check(rig.runner->evaluate_intent(d::InstrumentId{101},
                                      rig.limit(d::Side::BUY, 10, 1'000'000)) == none(),
          "paper: intent evaluated");
    const auto& in = rig.runner->intents();
    check(in.size() == 1 && in[0].status == r::EvaluationStatus::APPROVED &&
              in[0].send_status ==
                  std::optional<orc::SendRequestStatus>{orc::SendRequestStatus::SENT} &&
              !in[0].withheld,
          "paper: APPROVED and SENT through the gate");
    check(rig.runner->venue()->counters().submits_accepted == 1u, "paper: the sandbox took it");
    rig.advance(2 * millisecond);
    check(rig.runner->heartbeat() == none(), "paper: heartbeat polls the engine");
    const d::OrderStateMachine* order =
        rig.runner->engine()->order(d::OrderId{first_client_order_id});
    check(order != nullptr && order->state() == d::OrderState::FILLED &&
              order->cumulative_filled() == d::Quantity{10},
          "paper: order FILLED");
    check(rig.count(AT::ORDER_EVENT) == 2u, "paper: ACK and fill journaled");

    // A second intent sees the position (RMS inputs from the engine): 500
    // more would exceed max_position (500) with 10 held.
    check(rig.runner->evaluate_intent(d::InstrumentId{101},
                                      rig.limit(d::Side::BUY, 495, 1'000'000)) == none(),
          "paper: second intent evaluated");
    check(rig.runner->intents().back().status == r::EvaluationStatus::REJECTED &&
              rig.runner->intents().back().primary_code ==
                  std::optional<Code>{Code::RMS_POSITION_LIMIT},
          "paper: the filled position counts toward the position limit");

    // The position is valued at the last price seen by a heartbeat: 101 moves
    // to 110, and the next evaluation (for 102) carries gross exposure 1100.
    rig.advance(millisecond);
    rig.quote(101, 1'100'000);
    check(rig.runner->heartbeat() == none(), "paper: heartbeat after a price move");
    // An unscripted venue response: the port refuses, nothing is sent twice.
    check(rig.runner->evaluate_intent(d::InstrumentId{102},
                                      rig.limit(d::Side::SELL, 1, 2'500'000)) == none(),
          "paper: unscripted intent evaluated");
    std::optional<a::RiskEvaluationInputRecord> last_input;
    for (const a::JournalRecord& rec : rig.records()) {
        if (rec.type == AT::RISK_EVALUATION_INPUT) {
            const auto decoded = a::decode_risk_evaluation_input(rec.payload);
            check(decoded.has_value(), "paper: evaluation input decodes");
            if (decoded.has_value()) {
                last_input = decoded.value();
            }
        }
    }
    check(last_input && last_input->gross_exposure == d::Money::from_units(11'000'000) &&
              last_input->net_exposure == d::Money::from_units(11'000'000) &&
              last_input->open_order_count == 0u,
          "paper: exposure of the 101 position valued at the heartbeat's price");
    check(rig.runner->intents().back().send_status ==
              std::optional<orc::SendRequestStatus>{orc::SendRequestStatus::NOT_SENT},
          "paper: venue refusal is NOT_SENT");
    check(rig.runner->script_venue_order(d::OrderId{0}, ack_only()) == err(RE::VENUE_UNAVAILABLE),
          "paper: a zero client order ID cannot be scripted");

    // Fills and positions reconcile after a halt and recovery.
    check(rig.console.emergency_halt(paper_operator, "end of drill") == none(), "paper: halt");
    check(rig.console.reset_latch(paper_operator, "drill over; cause understood") == none(),
          "paper: reset");
    rig.advance(10 * millisecond);
    check(rig.console.request_recovery(paper_operator) == none(), "paper: recovery");
    rig.advance(10 * second);  // The approved-but-unsent request expires.
    rig.quote_all();
    check(rig.runner->heartbeat() == none(), "paper: heartbeat in RECONCILING");
    check(rig.console.reconcile() == none(), "paper: MATCH with a filled position");
}

// ---------------------------------------------------------------------------
// Emergency halt (Gate 0 C1)
// ---------------------------------------------------------------------------

void test_emergency_halt()
{
    Rig rig{State::PAPER};
    rig.bring_up(paper_operator);
    // A working (acknowledged, unfilled) order is cancelled by the policy.
    check(rig.runner->script_venue_order(d::OrderId{first_client_order_id}, ack_only()) == none(),
          "halt: venue scripted");
    check(rig.runner->evaluate_intent(d::InstrumentId{101},
                                      rig.limit(d::Side::BUY, 5, 1'000'000)) == none(),
          "halt: order sent");
    rig.advance(millisecond);
    check(rig.runner->heartbeat() == none(), "halt: ACK polled");
    check(rig.runner->engine()->order(d::OrderId{first_client_order_id})->state() ==
              d::OrderState::ACKNOWLEDGED,
          "halt: order working");

    check(rig.console.emergency_halt(paper_operator, "operator drill") == none(), "halt: issued");
    check(rig.runner->trading_state() == G::HALTED && rig.runner->kill_switch_active(),
          "halt: HALTED, latch set");
    check(rig.runner->kill_switch_cause() == std::optional<Cause>{Cause::KILL_SWITCH},
          "halt: cause KILL_SWITCH (no OPERATOR_HALT cause exists)");
    bool operator_record = false;
    for (const a::JournalRecord& rec : rig.records()) {
        if (rec.type == AT::OPERATOR_ACTION) {
            const auto k = ks::decode_kill_switch_record(rec.payload);
            operator_record = k && k->action == ks::KillSwitchAction::ACTIVATED &&
                              k->source == ks::ActivationSource::OPERATOR_COMMAND &&
                              k->cause == Cause::KILL_SWITCH &&
                              k->operator_id == std::optional<d::OperatorId>{paper_operator} &&
                              k->reason == "operator drill";
        }
    }
    check(operator_record, "halt: OPERATOR_ACTION journaled with operator, source, and reason");
    check(rig.runner->venue()->counters().cancels_accepted == 1u, "halt: working order cancelled");
    check(rig.runner->engine()->order(d::OrderId{first_client_order_id})->state() ==
              d::OrderState::CANCEL_PENDING,
          "halt: the cancel summary reached the engine (CANCEL_PENDING)");
    rig.advance(millisecond);
    check(rig.runner->heartbeat() == none(), "halt: heartbeat in HALTED");
    check(rig.runner->engine()->order(d::OrderId{first_client_order_id})->state() ==
              d::OrderState::CANCELLED,
          "halt: cancel confirmed");
    // New intents are rejected; nothing is sent.
    const auto sent_before = rig.runner->venue()->counters().submits_accepted;
    check(rig.runner->evaluate_intent(d::InstrumentId{101},
                                      rig.limit(d::Side::BUY, 1, 1'000'000)) == none(),
          "halt: intent in HALTED evaluated");
    check(rig.runner->intents().back().status == r::EvaluationStatus::REJECTED &&
              rig.runner->intents().back().primary_code ==
                  std::optional<Code>{Code::RMS_TRADING_DISABLED},
          "halt: RMS rejects (RMS_TRADING_DISABLED first)");
    check(rig.runner->venue()->counters().submits_accepted == sent_before, "halt: nothing sent");
    // A halt is never refused, even a second one or with a zero operator.
    check(rig.console.emergency_halt(d::OperatorId{0}, "") == none() &&
              rig.runner->trading_state() == G::HALTED,
          "halt: never refused");
}

// ---------------------------------------------------------------------------
// Two-step recovery (operator-procedures.md section 6; Gate 0 C5)
// ---------------------------------------------------------------------------

// DRYRUN-043-01 step 5, repeated through the console in SHADOW with operator
// 7001 (the dry-run's deviation was PAPER with operator 31; both are run).
void walk_recovery(State mode, d::OperatorId op)
{
    const std::string m = mode == State::SHADOW ? "shadow" : "paper";
    Rig rig{mode};
    rig.bring_up(op);
    const G target = d::to_global(mode);
    check(rig.console.emergency_halt(op, "incident drill") == none(), m + " recovery: halted");
    const auto epoch_after_halt = rig.runner->kill_switch_epoch();

    // Enable before the reset: refused, fails closed (stays HALTED).
    check(rig.console.human_enable(op, target) == err(RE::FAIL_CLOSED) &&
              rig.runner->trading_state() == G::HALTED,
          m + " recovery: enable before reset fails closed");
    auto t = rig.last_transition();
    check(t && t->outcome == d::TradingTransitionOutcome::INVALID,
          m + " recovery: refused enable journaled as invalid");

    // Recovery before the reset: CAUSE_NOT_CLEARED.
    check(rig.console.request_recovery(op) == err(RE::FAIL_CLOSED) &&
              rig.runner->trading_state() == G::HALTED,
          m + " recovery: recovery before reset fails closed");
    t = rig.last_transition();
    check(
        t && t->input.event == d::TradingEvent::OPERATOR_RECOVERY &&
            t->invalid_reason ==
                std::optional<d::TradingInvalidReason>{d::TradingInvalidReason::CAUSE_NOT_CLEARED},
        m + " recovery: CAUSE_NOT_CLEARED journaled");

    // Step one: the reset, refused for a zero operator or a bad reason.
    check(rig.console.reset_latch(d::OperatorId{0}, "reason") == err(RE::INVALID_OPERATOR),
          m + " recovery: zero operator refused");
    check(rig.console.reset_latch(op, "") == err(RE::INVALID_REASON),
          m + " recovery: empty reason refused");
    check(rig.console.reset_latch(op, std::string(ks::max_reason_bytes + 1, 'x')) ==
              err(RE::INVALID_REASON),
          m + " recovery: overlong reason refused");
    check(rig.runner->kill_switch_active(), m + " recovery: latch still set after refusals");
    check(rig.console.reset_latch(op, "root cause recorded; evidence frozen") == none(),
          m + " recovery: reset");
    check(!rig.runner->kill_switch_active() && rig.runner->trading_state() == G::HALTED,
          m + " recovery: latch clear, state stays HALTED");
    check(rig.runner->kill_switch_epoch() && epoch_after_halt &&
              rig.runner->kill_switch_epoch()->value() > epoch_after_halt->value(),
          m + " recovery: epoch moved forward");
    bool reset_record = false;
    for (const a::JournalRecord& rec : rig.records()) {
        if (rec.type == AT::OPERATOR_ACTION) {
            const auto k = ks::decode_kill_switch_record(rec.payload);
            reset_record = reset_record || (k && k->action == ks::KillSwitchAction::RESET &&
                                            k->operator_id == std::optional<d::OperatorId>{op});
        }
    }
    check(reset_record, m + " recovery: reset journaled with the operator");
    check(rig.console.reset_latch(op, "again") == err(RE::KILL_SWITCH_REFUSED),
          m + " recovery: second reset refused (NOT_ACTIVE)");

    // Step two: recovery, then an enable before MATCH fails closed.
    check(rig.console.request_recovery(d::OperatorId{0}) == err(RE::INVALID_OPERATOR),
          m + " recovery: zero operator recovery refused");
    check(rig.console.request_recovery(op) == none() &&
              rig.runner->trading_state() == G::RECONCILING,
          m + " recovery: OPERATOR_RECOVERY -> RECONCILING");
    check(rig.console.human_enable(op, target) == err(RE::FAIL_CLOSED) &&
              rig.runner->trading_state() == G::HALTED,
          m + " recovery: enable before MATCH fails closed to HALTED");
    t = rig.last_transition();
    check(t && t->invalid_reason ==
                   std::optional<d::TradingInvalidReason>{
                       d::TradingInvalidReason::RECONCILIATION_MATCH_MISSING},
          m + " recovery: RECONCILIATION_MATCH_MISSING journaled");

    // Again, properly: recovery (latch clear), MATCH, enable.
    check(rig.console.request_recovery(op) == none(), m + " recovery: recovery again");
    rig.quote_all();
    check(rig.console.reconcile() == none(), m + " recovery: MATCH");
    // A mode not configured is refused without a transition; LIVE fails closed.
    const G other = mode == State::SHADOW ? G::PAPER : G::SHADOW;
    const std::size_t before = rig.transitions().size();
    check(rig.console.human_enable(op, other) == err(RE::MODE_NOT_CONFIGURED) &&
              rig.transitions().size() == before && rig.runner->trading_state() == G::RECONCILING,
          m + " recovery: other mode refused, nothing applied");
    check(rig.console.human_enable(d::OperatorId{0}, target) == err(RE::INVALID_OPERATOR),
          m + " recovery: zero operator enable refused");
    check(rig.console.human_enable(op, target) == none() && rig.runner->trading_state() == target,
          m + " recovery: HUMAN_ENABLE resumes trading");
    check(rig.runner->summary().latch_resets == 1u && rig.runner->summary().recoveries == 3u,
          m + " recovery: counted");
}

void test_recovery()
{
    walk_recovery(State::SHADOW, shadow_operator);
    walk_recovery(State::PAPER, paper_operator);
}

void test_no_live_path()
{
    for (const G future : {G::LIVE, G::LIMITED_LIVE}) {
        Rig rig{State::PAPER};
        check(rig.runner->start() == none(), "live: start");
        rig.quote_all();
        check(rig.runner->heartbeat() == none() && rig.console.reconcile() == none(),
              "live: RECONCILING with MATCH");
        check(rig.console.human_enable(paper_operator, future) == err(RE::FAIL_CLOSED),
              "live: a future mode is refused");
        check(rig.runner->trading_state() == G::HALTED, "live: failed closed to HALTED");
        const auto t = rig.last_transition();
        check(t && t->invalid_reason ==
                       std::optional<d::TradingInvalidReason>{
                           d::TradingInvalidReason::FUTURE_MODE_NOT_AUTHORIZED},
              "live: FUTURE_MODE_NOT_AUTHORIZED journaled");
        for (const d::TradingTransition& tr : rig.transitions()) {
            check(!d::is_future_unauthorized(tr.to), "live: no transition into a future mode");
        }
    }
    // Hard stop: DISABLED, and nothing leaves it in place.
    Rig rig{State::SHADOW};
    rig.bring_up(shadow_operator);
    check(rig.console.hard_stop(d::OperatorId{0}) == err(RE::INVALID_OPERATOR),
          "stop: zero refused");
    check(rig.console.hard_stop(shadow_operator) == none() &&
              rig.runner->trading_state() == G::DISABLED,
          "stop: DISABLED");
    check(rig.runner->heartbeat() == err(RE::WRONG_STATE) &&
              rig.console.request_recovery(shadow_operator) == err(RE::WRONG_STATE),
          "stop: no recovery from DISABLED");
}

// ---------------------------------------------------------------------------
// Fail closed (trading-state-machine.md section 3)
// ---------------------------------------------------------------------------

void test_fail_closed()
{
    {
        Rig rig{State::PAPER};
        rig.bring_up(paper_operator);
        rig.advance(121 * second);  // Older than stale_halt_age.
        check(rig.runner->heartbeat() == err(RE::FAIL_CLOSED), "stale: heartbeat fails closed");
        check(rig.runner->trading_state() == G::HALTED && rig.runner->kill_switch_active() &&
                  rig.runner->kill_switch_cause() ==
                      std::optional<Cause>{Cause::MARKET_DATA_INVALID},
              "stale: HALTED through the kill switch (MARKET_DATA_INVALID)");
        bool alert = false;
        for (const obs::Alert& al : rig.runner->alerts()) {
            alert = alert || al.kind == obs::AlertKind::TRADING_HALTED;
        }
        check(alert, "stale: TRADING_HALTED alert raised");
    }
    {
        // The runner's own staleness limit (60 s) is tighter than the
        // source's (120 s): the runner, not the snapshot validity, halts.
        auto c = runner_config(State::PAPER);
        c.stale_halt_age = d::Duration{60 * second};
        Rig rig{State::PAPER,
                MockHttpTransport::Mode::OK,
                {MockStreamTransport::connected()},
                std::move(c)};
        rig.bring_up(paper_operator);
        rig.advance(61 * second);
        check(rig.runner->heartbeat() == err(RE::FAIL_CLOSED) &&
                  rig.runner->kill_switch_cause() ==
                      std::optional<Cause>{Cause::MARKET_DATA_INVALID},
              "stale (runner limit): fails closed before the source calls it stale");
    }
    {
        // A latching market-data error (snapshot identity exhausted) fails
        // closed through the kill switch.
        d::ManualClock clock{d::Timestamp{boot_time}};
        auto market = *ad::RecordedMarketDataAdapter::create(
            clock,
            ad::RecordedMarketDataIdentity{d::ProducerId{26},
                                           d::ContractId{18'446'744'073'709'551'612ULL},
                                           d::SequenceNumber{1}},
            d::Duration{120 * second});
        a::MemoryJournal journal;
        MockHttpTransport rest;
        MockStreamTransport stream;
        RecordingSecondarySink sink;
        rn::PlatformRunner runner{
            runner_config(State::SHADOW), journal, clock, market, sink, rest, stream};
        check(runner.start() == none(), "latching source: start");
        std::uint64_t id = 0;
        for (const std::uint64_t instrument : {101u, 102u}) {
            ++id;
            const auto h = d::ContractHeader::create(d::ContractId{id}, d::ProducerId{29},
                                                     d::SequenceNumber{id}, clock.peek());
            const auto e = d::MarketEvent::create(h.value(), d::InstrumentId{instrument},
                                                  d::MarketEventType::TRADE,
                                                  d::Price::from_units(1'000'000), d::Quantity{1},
                                                  clock.peek(), clock.peek(), d::SequenceNumber{1});
            check(runner.on_market_event(e.value()) == none(), "latching source: event");
        }
        bool failed = false;
        for (int i = 0; i < 6 && !failed; ++i) {
            failed = runner.heartbeat() == err(RE::FAIL_CLOSED);
        }
        check(failed &&
                  runner.kill_switch_cause() == std::optional<Cause>{Cause::MARKET_DATA_INVALID},
              "latching source: IDENTITY_EXHAUSTED fails closed (MARKET_DATA_INVALID)");
    }
    {
        Rig rig{State::SHADOW};
        rig.bring_up(shadow_operator);
        rig.advance(2 * hour);  // More than max_clock_forward_jump.
        check(rig.runner->heartbeat() == err(RE::FAIL_CLOSED) &&
                  rig.runner->kill_switch_cause() == std::optional<Cause>{Cause::TIME_UNRELIABLE},
              "clock jump: TIME_UNRELIABLE");
    }
    {
        // A backward clock step (TPLAT-067): the heartbeat fails closed, and
        // the session's journal still verifies with record times that never
        // decrease, every clamped record after its CLOCK_REGRESSION evidence.
        Rig rig{State::SHADOW};
        rig.bring_up(shadow_operator);
        const d::Timestamp before = rig.clock.peek();
        rig.clock.set_time(d::Timestamp{before.nanoseconds_since_epoch() - second});
        check(rig.runner->heartbeat() == err(RE::FAIL_CLOSED) &&
                  rig.runner->kill_switch_cause() == std::optional<Cause>{Cause::TIME_UNRELIABLE},
              "backward clock: TIME_UNRELIABLE");
        const auto records = rig.journal.read_all();
        check(records.has_value(), "backward clock: the journal verifies");
        if (records.has_value()) {
            const auto order = a::check_time_order(records.value());
            check(order.has_value() && order.value().backward_steps == 0u &&
                      order.value().clock_regressions >= 1u,
                  "backward clock: no record goes backward; the jump is evidenced");
            check(!(records.value().back().timestamp < before),
                  "backward clock: the last record is not before the jump");
        }
    }
    {
        Rig rig{State::SHADOW};
        rig.bring_up(shadow_operator);
        rig.journal.fail_next_append(a::MemoryFault::WRITE_FAILED);
        const auto result = rig.runner->evaluate_intent(d::InstrumentId{101},
                                                        rig.limit(d::Side::BUY, 1, 1'000'000));
        check(result == err(RE::JOURNAL_FAILED) && rig.runner->trading_state() != G::SHADOW,
              "journal failure: fails closed");
        check(rig.runner->summary().journal_failures >= 1u, "journal failure: counted");
    }
    {
        // Invalid market data in a trading state (a crossed book) fails closed.
        Rig rig{State::SHADOW};
        rig.bring_up(shadow_operator);
        rig.quote(101, 1'000'000);
        const d::Timestamp now = rig.clock.peek();
        const auto header = d::ContractHeader::create(d::ContractId{999'999}, d::ProducerId{29},
                                                      d::SequenceNumber{999'999}, now);
        const auto crossed = d::MarketEvent::create(
            header.value(), d::InstrumentId{101}, d::MarketEventType::BEST_BID,
            d::Price::from_units(2'000'000), d::Quantity{100}, now, now,
            d::SequenceNumber{++rig.feed_sequence[101]});
        check(rig.runner->on_market_event(crossed.value()) == none(), "crossed: event applied");
        check(rig.runner->heartbeat() == err(RE::FAIL_CLOSED) &&
                  rig.runner->trading_state() == G::HALTED,
              "crossed: invalid market state fails closed");
    }
    {
        Rig rig{State::SHADOW};
        check(rig.runner->start() == none(), "shadow venue: start");
        check(rig.runner->venue_disconnected() == err(RE::VENUE_UNAVAILABLE) &&
                  rig.runner->script_venue_order(d::OrderId{1}, ack_only()) ==
                      err(RE::VENUE_UNAVAILABLE),
              "shadow venue: no venue to script or disconnect");
    }
}

// ---------------------------------------------------------------------------
// Engine-halt latch parity (TPLAT-068 ruling, option (a))
// ---------------------------------------------------------------------------

// An engine-raised halt goes through the kill switch: the latch is set with
// the engine's cause, the kill switch journals it, the runner observes it,
// and recovery is the same two steps as for every other halt (refusals
// included). Leaves the runner in RECONCILING.
void check_engine_halt(Rig& rig, Cause cause, const std::string& p)
{
    const d::OperatorId op = paper_operator;
    check(rig.runner->trading_state() == G::HALTED && rig.runner->kill_switch_active() &&
              rig.runner->kill_switch_cause() == std::optional<Cause>{cause},
          p + ": HALTED, latch set with the engine's cause");
    const orc::OrchestrationEngine* engine = rig.runner->engine();
    check(engine != nullptr && engine->triggers() == std::vector<Cause>{cause} &&
              engine->counters().fail_closed_triggers == 1u &&
              rig.runner->summary().fail_closed_activations == 0u,
          p + ": raised once, by the engine");
    bool activation = false;
    std::size_t halted = 0;
    for (const a::JournalRecord& rec : rig.records()) {
        if (rec.type == AT::ALERT && rec.producer == kill_producer) {
            const auto k = ks::decode_kill_switch_record(rec.payload);
            activation = activation || (k && k->action == ks::KillSwitchAction::ACTIVATED &&
                                        k->source == ks::ActivationSource::FAIL_CLOSED_TRIGGER &&
                                        k->cause == cause);
        }
        if (rec.type == AT::TRADING_STATE_TRANSITION) {
            const auto t = ks::decode_trading_transition(rec.payload);
            halted += t && t->to == G::HALTED && t->input.cause == cause ? 1u : 0u;
        }
    }
    check(activation, p + ": activation journaled by the kill switch");
    check(halted == 1u, p + ": the halt journaled once (no duplicate from the engine)");
    bool alert = false;
    for (const obs::Alert& al : rig.runner->alerts()) {
        alert = alert || al.kind == obs::AlertKind::TRADING_HALTED;
    }
    check(alert, p + ": the runner observed the halt (TRADING_HALTED alert)");

    // Recovery and enable before the reset fail closed (CAUSE_NOT_CLEARED).
    check(rig.console.request_recovery(op) == err(RE::FAIL_CLOSED) &&
              rig.runner->trading_state() == G::HALTED,
          p + ": recovery before the reset fails closed");
    const auto t = rig.last_transition();
    check(
        t && t->input.event == d::TradingEvent::OPERATOR_RECOVERY &&
            t->invalid_reason ==
                std::optional<d::TradingInvalidReason>{d::TradingInvalidReason::CAUSE_NOT_CLEARED},
        p + ": CAUSE_NOT_CLEARED journaled");
    check(rig.console.human_enable(op, G::PAPER) == err(RE::FAIL_CLOSED) &&
              rig.runner->trading_state() == G::HALTED,
          p + ": enable before the reset fails closed");

    // Step one: the reset, refused for a zero operator or a bad reason.
    check(rig.console.reset_latch(d::OperatorId{0}, "reason") == err(RE::INVALID_OPERATOR),
          p + ": zero operator reset refused");
    check(rig.console.reset_latch(op, "") == err(RE::INVALID_REASON), p + ": empty reason refused");
    check(rig.console.reset_latch(op, std::string(ks::max_reason_bytes + 1, 'x')) ==
              err(RE::INVALID_REASON),
          p + ": overlong reason refused");
    check(rig.runner->kill_switch_active(), p + ": latch still set after the refusals");
    check(rig.console.reset_latch(op, "engine halt understood; evidence frozen") == none() &&
              !rig.runner->kill_switch_active() && rig.runner->trading_state() == G::HALTED,
          p + ": reset clears the latch; state stays HALTED");
    check(rig.console.reset_latch(op, "again") == err(RE::KILL_SWITCH_REFUSED),
          p + ": second reset refused (already cleared)");

    // Step two: recovery.
    check(rig.console.request_recovery(d::OperatorId{0}) == err(RE::INVALID_OPERATOR),
          p + ": zero operator recovery refused");
    check(rig.console.request_recovery(op) == none() &&
              rig.runner->trading_state() == G::RECONCILING,
          p + ": OPERATOR_RECOVERY -> RECONCILING");
}

// MATCH, then the human enable resumes PAPER.
void check_match_and_enable(Rig& rig, const std::string& p)
{
    check(rig.console.human_enable(paper_operator, G::PAPER) == err(RE::FAIL_CLOSED) &&
              rig.runner->trading_state() == G::HALTED,
          p + ": enable before MATCH fails closed");
    check(rig.console.request_recovery(paper_operator) == none(), p + ": recovery again");
    rig.quote_all();
    check(rig.console.reconcile() == none(), p + ": MATCH");
    check(rig.console.human_enable(paper_operator, G::PAPER) == none() &&
              rig.runner->trading_state() == G::PAPER && !rig.runner->kill_switch_active(),
          p + ": HUMAN_ENABLE resumes PAPER");
}

void test_engine_halt_parity()
{
    {
        // EXECUTION_DISCONNECT: a venue disconnect with no order held.
        Rig rig{State::PAPER};
        rig.bring_up(paper_operator);
        check(rig.runner->venue_disconnected() == err(RE::FAIL_CLOSED), "disconnect: fails closed");
        check_engine_halt(rig, Cause::EXECUTION_DISCONNECT, "disconnect");
        check(rig.runner->venue_reconnected() == none(), "disconnect: reconnected");
        check_match_and_enable(rig, "disconnect");
        // Sending works again: the gate is at the new epoch, the latch clear.
        check(rig.runner->script_venue_order(d::OrderId{first_client_order_id}, ack_only()) ==
                      none() &&
                  rig.runner->evaluate_intent(d::InstrumentId{101},
                                              rig.limit(d::Side::BUY, 5, 1'000'000)) == none() &&
                  rig.runner->intents().back().send_status ==
                      std::optional<orc::SendRequestStatus>{orc::SendRequestStatus::SENT},
              "disconnect: an order is SENT after the recovery");
    }
    {
        // ORDER_STATE_UNKNOWN: the venue holds the order, but its responses
        // are lost, so the send times out. The venue allows one action per
        // 10 s, so it refuses the halt's cancel and the order stays working;
        // the query then finds it, and the views MATCH.
        auto c = runner_config(State::PAPER);
        c.venue_fixture.rate_limit = sb::RateLimitMode::REFUSE_CALL;
        c.venue_fixture.max_actions_per_window = 1u;
        c.venue_fixture.rate_window = d::Duration{10 * second};
        Rig rig{State::PAPER,
                MockHttpTransport::Mode::OK,
                {MockStreamTransport::connected()},
                std::move(c)};
        rig.bring_up(paper_operator);
        sb::XtsOrderScript lost = ack_only();
        lost.fate = ad::SubmitFate::RESPONSES_LOST;
        check(rig.runner->script_venue_order(d::OrderId{first_client_order_id}, lost) == none() &&
                  rig.runner->evaluate_intent(d::InstrumentId{101},
                                              rig.limit(d::Side::BUY, 5, 1'000'000)) == none(),
              "unknown: order sent");
        rig.advance(5 * second);  // send_ack_window.
        check(rig.runner->heartbeat() == err(RE::FAIL_CLOSED),
              "unknown: send timeout fails closed");
        check(rig.runner->venue()->counters().cancels_refused_by_rate_limit == 1u,
              "unknown: the halt's cancel was sent and refused by the venue's limit");
        rig.advance(second);
        check(rig.runner->heartbeat() == none(), "unknown: heartbeat in HALTED");
        const d::OrderStateMachine* order =
            rig.runner->engine()->order(d::OrderId{first_client_order_id});
        check(order != nullptr && order->state() == d::OrderState::ACKNOWLEDGED,
              "unknown: the query found the order working");
        check_engine_halt(rig, Cause::ORDER_STATE_UNKNOWN, "unknown");
        check_match_and_enable(rig, "unknown");
    }
    {
        // INVALID_ORDER_TRANSITION: an unsolicited cancel rejection of a
        // working order has no row. The order goes to
        // RECONCILIATION_REQUIRED, which only a reconciliation resolution
        // settles; the runner applies none, so the MATCH is refused and
        // trading fails closed again (the full sequence to the enable is
        // covered at the engine, orchestration_test U1-U5).
        Rig rig{State::PAPER};
        rig.bring_up(paper_operator);
        sb::XtsOrderScript bad = ack_only();
        bad.on_submit.push_back(ad::ScriptedEvent::signal(d::Duration{millisecond},
                                                          d::OrderEventType::CANCEL_REJECTED));
        bad.adversarial = true;
        check(rig.runner->script_venue_order(d::OrderId{first_client_order_id}, bad) == none() &&
                  rig.runner->evaluate_intent(d::InstrumentId{101},
                                              rig.limit(d::Side::BUY, 5, 1'000'000)) == none(),
              "invalid: order sent");
        rig.advance(millisecond);
        check(rig.runner->heartbeat() == err(RE::FAIL_CLOSED), "invalid: fails closed");
        check(rig.runner->venue()->counters().cancels_accepted == 1u,
              "invalid: the kill switch cancelled the working order");
        check_engine_halt(rig, Cause::INVALID_ORDER_TRANSITION, "invalid");
        rig.quote_all();
        // A MISMATCH in RECONCILING is the state machine's own transition back
        // to HALTED (not a fail-closed trigger), so the latch stays clear.
        check(rig.console.reconcile() == err(RE::FAIL_CLOSED) &&
                  rig.runner->trading_state() == G::HALTED && !rig.runner->kill_switch_active(),
              "invalid: no MATCH with the order unresolved; back to HALTED");
        check(rig.console.human_enable(paper_operator, G::PAPER) == err(RE::FAIL_CLOSED) &&
                  rig.runner->trading_state() == G::HALTED,
              "invalid: enable refused");
    }
}

// A DhanHQ v2 market-data adapter as the port (ADR-0004 Addendum 1), with a
// feed gap through an in-memory DhanFeedTransportPort.
class MockDhanTransport final : public ad::DhanFeedTransportPort {
  public:
    [[nodiscard]] ad::DhanFeedOpenStatus open(const ad::DhanFeedSubscription&) noexcept override
    {
        return ad::DhanFeedOpenStatus::STARTED;
    }
    [[nodiscard]] std::optional<ad::DhanFeedFrame> poll() noexcept override
    {
        if (frames.empty()) {
            return std::nullopt;
        }
        ad::DhanFeedFrame f = frames.front();
        frames.pop_front();
        return f;
    }
    void close() noexcept override {}
    std::deque<ad::DhanFeedFrame> frames;
};

void test_dhan_feed_gap()
{
    d::ManualClock clock{d::Timestamp{boot_time}};
    auto created = ad::DhanMarketDataAdapter::create(
        ad::DhanMarketDataConfig{{ad::DhanInstrumentMapping{1, 1'001, d::InstrumentId{101}},
                                  ad::DhanInstrumentMapping{1, 1'002, d::InstrumentId{102}}},
                                 ad::DhanFeedMode::QUOTE,
                                 d::ProducerId{40},
                                 d::ContractId{7'000'000},
                                 d::SequenceNumber{1},
                                 d::Duration{120 * second},
                                 d::Duration{30 * second},
                                 16},
        clock);
    check(created.has_value(), "dhan: adapter created");
    if (!created.has_value()) {
        return;
    }
    ad::DhanMarketDataAdapter feed = created.value();
    a::MemoryJournal journal;
    MockHttpTransport rest;
    MockStreamTransport stream;
    RecordingSecondarySink sink;
    MockDhanTransport transport;
    rn::PlatformRunner runner{
        runner_config(State::SHADOW), journal, clock, feed, sink, rest, stream};
    ks::OperatorConsole console{runner};
    check(runner.start() == none(), "dhan: start");
    transport.frames.push_back(ad::DhanFeedFrame{ad::DhanFeedFrameKind::CONNECTED, {}});
    check(feed.pump(transport).has_value() && feed.connected(), "dhan: connected");
    std::uint64_t id = 0;
    std::map<std::uint64_t, std::uint64_t> seq;
    const auto quote = [&](std::uint64_t instrument, std::int64_t units) {
        const d::MarketEventType types[] = {
            d::MarketEventType::BEST_BID, d::MarketEventType::BEST_ASK, d::MarketEventType::TRADE};
        const std::int64_t prices[] = {units - 500, units + 500, units};
        for (int i = 0; i < 3; ++i) {
            ++id;
            const auto h = d::ContractHeader::create(d::ContractId{id}, d::ProducerId{29},
                                                     d::SequenceNumber{id}, clock.peek());
            const auto e = d::MarketEvent::create(
                h.value(), d::InstrumentId{instrument}, types[i], d::Price::from_units(prices[i]),
                d::Quantity{1}, clock.peek(), clock.peek(), d::SequenceNumber{++seq[instrument]});
            check(runner.on_market_event(e.value()) == none(), "dhan: event applied");
        }
    };
    quote(101, 1'000'000);
    quote(102, 2'500'000);
    check(runner.heartbeat() == none() && console.reconcile() == none() &&
              console.human_enable(shadow_operator, G::SHADOW) == none(),
          "dhan: SHADOW on the DhanHQ port");
    transport.frames.push_back(ad::DhanFeedFrame{ad::DhanFeedFrameKind::DISCONNECTED, {}});
    const auto pumped = feed.pump(transport);
    check(pumped.has_value() && pumped.report().gaps == 1u && !feed.connected(),
          "dhan: disconnect is a gap");
    check(runner.heartbeat() == err(RE::FAIL_CLOSED) && runner.trading_state() == G::HALTED &&
              runner.kill_switch_cause() == std::optional<Cause>{Cause::MARKET_DATA_INVALID},
          "dhan: the gap fails closed (MARKET_DATA_INVALID)");
}

// ---------------------------------------------------------------------------
// Self-tests and start-up refusals
// ---------------------------------------------------------------------------

void expect_self_test_failure(Rig& rig, ST failing, std::string_view what)
{
    check(rig.runner->start() == err(RE::SELF_TEST_FAILED), std::string{what} + ": refused");
    check(rig.runner->trading_state() == G::DISABLED, std::string{what} + ": DISABLED");
    const auto& results = rig.runner->self_tests().results;
    check(results[static_cast<std::size_t>(failing)] == std::optional<bool>{false},
          std::string{what} + ": the failing self-test is reported");
    for (std::size_t i = 0; i < static_cast<std::size_t>(failing); ++i) {
        check(results[i] == std::optional<bool>{true}, std::string{what} + ": earlier passed");
    }
    for (std::size_t i = static_cast<std::size_t>(failing) + 1; i < rn::self_test_count; ++i) {
        check(!results[i].has_value(), std::string{what} + ": later not run");
    }
    check(rig.runner->heartbeat() == err(RE::WRONG_STATE), std::string{what} + ": nothing runs");
}

void test_self_tests()
{
    {
        Rig rig{State::PAPER, MockHttpTransport::Mode::NOT_SENT};
        expect_self_test_failure(rig, ST::XTS_REST_ROUND_TRIP, "rest NOT_SENT");
        check(rig.stream.opens() == 0, "rest NOT_SENT: stream never opened");
    }
    {
        Rig rig{State::SHADOW, MockHttpTransport::Mode::BAD_LOGIN};
        expect_self_test_failure(rig, ST::XTS_REST_ROUND_TRIP, "rest bad login");
        check(rig.rest.operations().size() == 1u, "rest bad login: no book request");
    }
    {
        Rig rig{State::SHADOW, MockHttpTransport::Mode::BAD_BOOK};
        expect_self_test_failure(rig, ST::XTS_REST_ROUND_TRIP, "rest bad book");
    }
    {
        Rig rig{State::PAPER, MockHttpTransport::Mode::OK, {}};
        expect_self_test_failure(rig, ST::XTS_STREAM_ROUND_TRIP, "stream silent");
        check(rig.stream.closes() == 1, "stream silent: closed");
    }
    {
        Rig rig{State::PAPER,
                MockHttpTransport::Mode::OK,
                {MockStreamTransport::connected(), MockStreamTransport::disconnected()}};
        expect_self_test_failure(rig, ST::XTS_STREAM_ROUND_TRIP, "stream gap");
    }
    {
        Rig rig{State::PAPER,
                MockHttpTransport::Mode::OK,
                {MockStreamTransport::connected(), MockStreamTransport::connected()}};
        expect_self_test_failure(rig, ST::XTS_STREAM_ROUND_TRIP, "stream reconnect gap");
    }
    {
        // A keep-alive after CONNECTED is fine.
        Rig rig{State::PAPER,
                MockHttpTransport::Mode::OK,
                {MockStreamTransport::connected(), MockStreamTransport::heartbeat()}};
        check(rig.runner->start() == none(), "stream heartbeat: passes");
    }
    {
        Rig rig{State::SHADOW};
        check(rig.journal.halted() == false, "journal: open");
        rig.journal.fail_next_append(a::MemoryFault::WRITE_FAILED);
        check(rig.runner->start() == err(RE::JOURNAL_FAILED) &&
                  rig.runner->trading_state() == G::DISABLED,
              "journal at boot: BOOT_FAILED -> DISABLED");
    }
    {
        // Subscriptions: an instrument already subscribed fails the self-test.
        Rig rig{State::SHADOW};
        check(!rig.market.subscribe(d::InstrumentId{102}).has_value(), "pre-subscribed");
        expect_self_test_failure(rig, ST::INSTRUMENTS_SUBSCRIBED, "subscription");
    }
}

void test_startup_refusals()
{
    const auto refused = [](rn::RunnerConfig c, RE want, std::string_view what) {
        Rig rig{State::PAPER,
                MockHttpTransport::Mode::OK,
                {MockStreamTransport::connected()},
                std::move(c)};
        check(rig.runner->start() == err(want), std::string{what} + ": refused");
        check(rig.runner->trading_state() == G::DISABLED, std::string{what} + ": DISABLED");
        check(rig.rest.operations().empty(), std::string{what} + ": no transport used");
    };
    {
        auto c = runner_config(State::PAPER);
        c.instruments.clear();
        refused(std::move(c), RE::INVALID_CONFIG, "no instruments");
    }
    {
        auto c = runner_config(State::PAPER);
        c.instruments.push_back(d::InstrumentId{101});
        refused(std::move(c), RE::INVALID_CONFIG, "duplicate instrument");
    }
    {
        auto c = runner_config(State::PAPER);
        c.identity.kill_switch = c.identity.runner;
        refused(std::move(c), RE::INVALID_CONFIG, "shared producer");
    }
    {
        auto c = runner_config(State::PAPER);
        c.identity.first_kill_switch_epoch = d::KillSwitchEpoch{0};
        refused(std::move(c), RE::INVALID_CONFIG, "zero epoch");
    }
    {
        auto c = runner_config(State::PAPER);
        c.stale_halt_age = d::Duration{0};
        refused(std::move(c), RE::INVALID_CONFIG, "zero staleness");
    }
    {
        auto c = runner_config(State::PAPER);
        c.probe.max_stream_frames = 0u;
        refused(std::move(c), RE::INVALID_CONFIG, "zero stream frames");
    }
    {
        auto c = runner_config(State::PAPER);
        const std::size_t at = c.risk_config_text.find("max_open_orders = 10");
        check(at != std::string::npos, "fixture: max_open_orders line");
        c.risk_config_text.replace(at, std::string_view{"max_open_orders = 10"}.size(),
                                   "max_open_orders = 11");
        refused(std::move(c), RE::CONFIG_REJECTED, "risk config not the approved one");
    }
    {
        auto c = runner_config(State::PAPER);
        c.approval = approval(State::SHADOW);
        refused(std::move(c), RE::CONFIG_REJECTED, "approval for another config");
    }
    {
        auto c = runner_config(State::PAPER);
        c.orchestration.send_ack_window = d::Duration{6 * second};
        refused(std::move(c), RE::CONFIG_REJECTED, "orchestration windows not approved");
    }
    {
        auto c = runner_config(State::PAPER);
        c.venue_fixture.response_latency = d::Duration{-1};
        refused(std::move(c), RE::CONFIG_REJECTED, "venue fixture invalid");
    }
    {
        // The SHADOW runner needs no orchestration approval or fixture.
        auto c = runner_config(State::SHADOW);
        c.orchestration.send_ack_window = d::Duration{6 * second};
        c.venue_fixture.response_latency = d::Duration{-1};
        Rig rig{State::SHADOW,
                MockHttpTransport::Mode::OK,
                {MockStreamTransport::connected()},
                std::move(c)};
        check(rig.runner->start() == none(), "shadow: PAPER-only settings unused");
    }
}

// ---------------------------------------------------------------------------
// Status query and determinism
// ---------------------------------------------------------------------------

std::string drill_status()
{
    Rig rig{State::PAPER};
    rig.bring_up(paper_operator);
    (void)rig.runner->evaluate_intent(d::InstrumentId{101},
                                      rig.limit(d::Side::BUY, 5'000, 1'000'000));
    (void)rig.console.emergency_halt(paper_operator, "status drill");
    (void)rig.runner->evaluate_intent(d::InstrumentId{101}, rig.limit(d::Side::BUY, 1, 1'000'000));
    const auto status = rig.console.status();
    check(status.has_value(), "status: produced");
    return status.value_or("");
}

void test_status()
{
    const std::string s = drill_status();
    for (const std::string_view line :
         {"trading_state HALTED\n", "mode PAPER\n", "kill_switch_active 1\n",
          "kill_switch_cause KILL_SWITCH\n", "self_test{name=\"XTS_REST_ROUND_TRIP\"} PASS\n",
          "self_test{name=\"XTS_STREAM_ROUND_TRIP\"} PASS\n",
          "rejections_by_primary_code{code=\"RMS_ORDER_SIZE\"} 1\n",
          "rejections_by_primary_code{code=\"RMS_TRADING_DISABLED\"} 1\n", "operator_halts 1\n",
          "alert kind=TRADING_HALTED severity=CRITICAL", "# observability\n",
          "reachable_state PAPER\n", "reachable_state SHADOW\n"}) {
        check(contains(s, line), "status: contains " + std::string{line});
    }
    check(!contains(s, "LIMITED_LIVE\n") && !contains(s, "reachable_state LIVE"),
          "status: no future mode reachable");
    check(drill_status() == s, "status: deterministic (same inputs, same text)");
}

// ---------------------------------------------------------------------------
// Console session (scripted mode)
// ---------------------------------------------------------------------------

void test_session()
{
    Rig rig{State::PAPER};
    const std::string script = "# DRYRUN-043-01 walk-through, PAPER\n"
                               "start\n"
                               "tick 101 BEST_BID 99.95 100\n"
                               "tick 101 BEST_ASK 100.05 100\n"
                               "tick 101 TRADE 100 100\n"
                               "tick 102 BEST_BID 249.95 100\n"
                               "tick 102 BEST_ASK 250.05 100\n"
                               "tick 102 TRADE 250 100\n"
                               "heartbeat\n"
                               "enable 31 PAPER\n"
                               "recover 31\n"
                               "reconcile\n"
                               "enable 31 PAPER\n"
                               "venue 90000 FILL 10 100\n"
                               "intent 101 5 BUY 10 LIMIT 100\n"
                               "advance 1\n"
                               "heartbeat\n"
                               "halt 31 drill\n"
                               "recover 31\n"
                               "reset 31 cause cleared\n"
                               "recover 31\n"
                               "bogus command\n"
                               "advance x\n"
                               "quit\n"
                               "status\n";
    const std::string out = rig.session.run_script(script);
    for (const std::string_view line :
         {"> start\nok state=DATA_WARMUP latch=CLEAR\n", "> heartbeat\nok state=RECONCILING",
          "> enable 31 PAPER\nerror FAIL_CLOSED state=HALTED latch=CLEAR\n",
          "> recover 31\nok state=RECONCILING latch=CLEAR\n",
          "> reconcile\nok state=RECONCILING latch=CLEAR\n",
          "> enable 31 PAPER\nok state=PAPER latch=CLEAR\n",
          "> intent 101 5 BUY 10 LIMIT 100\nok state=PAPER latch=CLEAR\n",
          "> advance 1\nok now=", "> halt 31 drill\nok state=HALTED latch=SET\n",
          "> recover 31\nerror FAIL_CLOSED state=HALTED latch=SET\n",
          "> reset 31 cause cleared\nok state=HALTED latch=CLEAR\n",
          "> recover 31\nok state=RECONCILING latch=CLEAR\n",
          "> bogus command\nerror INVALID_COMMAND\n", "> advance x\nerror INVALID_ARGUMENT\n",
          "> quit\nok quit\n"}) {
        check(contains(out, line), "session: transcript has " + std::string{line});
    }
    check(!contains(out, "> status"), "session: nothing runs after quit");
    check(rig.session.finished() && rig.session.commands() == 23u,
          "session: 23 commands, comments skipped");
    check(rig.session.errors() == 4u, "session: four errors (two refusals, two parse errors)");
    const d::OrderStateMachine* order =
        rig.runner->engine()->order(d::OrderId{first_client_order_id});
    check(order != nullptr && order->state() == d::OrderState::FILLED, "session: order filled");
    check(rig.session.execute("").empty() && rig.session.execute("   # note").empty(),
          "session: blank and comment lines give nothing");
    Rig other{State::SHADOW};
    const std::string status = other.session.execute("status");
    check(contains(status, "> status\n# platform status (TPLAT-064)\ntrading_state BOOT\n"),
          "session: status report");
}

// ---------------------------------------------------------------------------
// DRYRUN-043-01 human walk-through pack (TPLAT-070; operator-procedures.md
// sections 8.2 to 8.6)
// ---------------------------------------------------------------------------

// The text between `first` (included) and the next `last` (included).
std::string excerpt(const std::string& text, std::string_view first, std::string_view last)
{
    const std::size_t start = text.find(first);
    if (start == std::string::npos) {
        return {};
    }
    const std::size_t end = text.find(last, start);
    return end == std::string::npos ? std::string{} : text.substr(start, end + last.size() - start);
}

// Each command line of a transcript and the first line of its result.
std::string projection(const std::string& transcript)
{
    std::istringstream lines{transcript};
    std::string out;
    std::string line;
    while (std::getline(lines, line)) {
        if (line.starts_with("> ")) {
            out += line + "\n";
            if (std::getline(lines, line)) {
                out += line + "\n";
            }
        }
    }
    return out;
}

// The k-th (1-based) status report of a transcript.
std::string status_report(const std::string& transcript, int k)
{
    std::size_t at = 0;
    for (int i = 0; i < k; ++i) {
        at = transcript.find("> status\n", i == 0 ? 0 : at + 1);
        if (at == std::string::npos) {
            return {};
        }
    }
    const std::size_t end = transcript.find("\n> ", at + 1);
    return transcript.substr(at, end == std::string::npos ? std::string::npos : end - at);
}

// The approval file of section 8.2 (main.cpp's "key = value" format).
std::string approval_file(State mode)
{
    return "config_version = RISK-RUNNER-64\nchecksum = " + hex(*base_config(mode).checksum) +
           "\nchange_record_id = CR-2026-0640\nauthor = author-a\napprover = approver-b\n"
           "approved_at_ns = " +
           std::to_string(approval_time) + "\n";
}

void walk_pack(const std::string& runbook, State mode)
{
    const bool shadow = mode == State::SHADOW;
    const std::string m = shadow ? "pack shadow: " : "pack paper: ";
    const std::string header = shadow ? "# DRYRUN-043-01 human walk-through (TPLAT-070), SHADOW, "
                                        "operator 7001\n"
                                      : "# DRYRUN-043-01 human walk-through (TPLAT-070), PAPER, "
                                        "operator 31\n";
    check(contains(runbook, "```text\n" + config_text(mode) + "```\n"),
          m + "risk config file in the runbook");
    check(contains(runbook, "```text\n" + approval_file(mode) + "```\n"),
          m + "approval file in the runbook");
    const std::string script = excerpt(runbook, header, "\nquit\n");
    check(!script.empty() && contains(runbook, "```text\n" + script + "```\n"),
          m + "script in the runbook");

    // The script through the console, as trading_platform_runner runs it.
    Rig rig{mode};
    const std::string out = rig.session.run_script(script);
    check(rig.session.finished() && rig.session.commands() == (shadow ? 53u : 54u) &&
              rig.session.errors() == 12u,
          m + "commands and errors as documented");
    const std::string expected = projection(out);
    check(!expected.empty() && contains(runbook, "```text\n" + expected + "```\n"),
          m + "documented transcript matches the console");

    // What section 8.4 tells the operator to check in each status report.
    const std::string requests_sent = shadow ? "requests_sent 0\n" : "requests_sent 1\n";
    const std::string s1 = status_report(out, 1);
    check(contains(s1, "trading_state BOOT\n") &&
              contains(s1, "self_test{name=\"XTS_REST_ROUND_TRIP\"} NOT_RUN\n"),
          m + "step 1: BOOT, self-tests not run");
    const std::string s2 = status_report(out, 2);
    check(contains(s2, shadow ? "trading_state SHADOW\n" : "trading_state PAPER\n") &&
              contains(s2, "self_test{name=\"XTS_REST_ROUND_TRIP\"} PASS\n") &&
              contains(s2, "self_test{name=\"XTS_STREAM_ROUND_TRIP\"} PASS\n") &&
              !contains(s2, "reachable_state LIVE") &&
              !contains(s2, "reachable_state LIMITED_LIVE") &&
              contains(s2, "tp_reconciliations_total{status=\"MATCH\"} 1\n") &&
              contains(s2, requests_sent),
          m + "step 2: trading, self-tests pass, no future mode, MATCH");
    check(shadow ? contains(s2, "requests_withheld 1\n")
                 : contains(s2, "client_order_id=90000 send=SENT") &&
                       contains(s2, "engine_unresolved 0\n"),
          m + "step 2: zero sends in SHADOW; the PAPER order sent and resolved");
    check(contains(s2, "tp_market_sequence_regressions_total 3\n"),
          m + "observation O-1: three sequence anomalies per warm-up round");
    const std::string s3 = status_report(out, 3);
    check(contains(s3, "kill_switch_active 1\n") &&
              contains(s3, "kill_switch_cause MARKET_DATA_INVALID\n") &&
              contains(s3, "alert kind=MARKET_DATA_STALE_ERROR") &&
              contains(s3, "state=HALTED cause=MARKET_DATA_INVALID") &&
              contains(s3, "rejections_by_primary_code{code=\"RMS_TRADING_DISABLED\"} 1\n"),
          m + "step 3: stale data halts with the latch set (observation O-3)");
    const std::string s4 = status_report(out, 4);
    check(contains(s4, "kill_switch_cause KILL_SWITCH\n") && contains(s4, "operator_halts 1\n") &&
              contains(s4, "latch_resets 1\n") && contains(s4, "state=HALTED cause=KILL_SWITCH"),
          m + "step 5: emergency halt by the operator");
    const std::string s5 = status_report(out, 5);
    check(contains(s5, "trading_state DISABLED\n") && contains(s5, "latch_resets 2\n") &&
              contains(s5, "alert kind=TRADING_DISABLED") && contains(s5, requests_sent),
          m + "step 6: hard stop to DISABLED");
}

void test_walkthrough_pack(const std::filesystem::path& root)
{
    const std::string runbook = read_text(root / "docs" / "runbooks" / "operator-procedures.md");
    walk_pack(runbook, State::SHADOW);
    walk_pack(runbook, State::PAPER);

    // Observation O-4: in PAPER, a halt before a heartbeat applies the fill
    // leaves the order unresolved, and reconciliation cannot reach MATCH.
    std::string script =
        excerpt(runbook, "# DRYRUN-043-01 human walk-through (TPLAT-070), PAPER, operator 31\n",
                "\nquit\n");
    const std::size_t poll = script.find("advance 1\nheartbeat\n");
    check(poll != std::string::npos, "pack paper: the script polls the fill before the halt");
    if (poll != std::string::npos) {
        script.erase(poll, std::string_view{"advance 1\nheartbeat\n"}.size());
    }
    Rig rig{State::PAPER};
    const std::string out = rig.session.run_script(script);
    const std::string_view resumed = "> enable 31 PAPER\nok state=PAPER";
    const std::size_t first_enable = out.find(resumed);
    check(contains(out, "> reconcile\nerror FAIL_CLOSED state=HALTED latch=CLEAR\n") &&
              first_enable != std::string::npos &&
              out.find(resumed, first_enable + 1) == std::string::npos &&
              contains(status_report(out, 5), "engine_unresolved 1\n"),
          "pack paper: observation O-4 (unresolved order, no MATCH, no resume after the halt)");

    // The structure of the pack and its empty sign-off rows (never filled by
    // an agent).
    check(contains(runbook, "### 8.1 Agent desk check (TPLAT-043, historical)") &&
              contains(runbook, "### 8.2 Human walk-through pack (TPLAT-070): preparation") &&
              contains(runbook, "### 8.3 Running the walk-through") &&
              contains(runbook, "### 8.4 Steps, expected results, and the step 5 deviation") &&
              contains(runbook, "### 8.5 Expected transcripts") &&
              contains(runbook, "### 8.6 Sign-off (human)"),
          "pack: sections 8.1 to 8.6");
    check(contains(runbook, "**Step 5 deviation of the desk check, resolved.**") &&
              contains(runbook, "`runner::PlatformRunner` runs the canonical two-step\n"
                                "recovery in both modes"),
          "pack: step 5 deviation resolved in both modes");
    check(contains(runbook, "--start-ns 1767584100000000000 --script walk-shadow.txt") &&
              contains(runbook, "--start-ns 1767584100000000000 --script walk-paper.txt") &&
              contains(runbook, "`# commands 53 errors 12`") &&
              contains(runbook, "`# commands 54 errors 12`"),
          "pack: command lines and end lines");
    check(contains(runbook, "| Role | Name | Date | Commit walked | Modes run | Evidence reference "
                            "| Signature |\n") &&
              contains(runbook,
                       "| Lead Operator | Operator A | 2/10/2026 | eee22ff | SHADOW, PAPER |") &&
              contains(
                  runbook,
                  "| Independent Reviewer | Reviewer B | 2/10/2026 | eee22ff | SHADOW, PAPER |") &&
              contains(runbook, "| OA |\n") && contains(runbook, "| RB |\n") &&
              !contains(runbook, "| Lead Operator | Claude") &&
              !contains(runbook, "| Independent Reviewer | Google"),
          "pack: sign-off rows present and signed by dual humans (Operator A, Reviewer B)");
    check(contains(runbook, "| Human sign-off | COMPLETE: signed in section 8.6 by two different "
                            "humans") &&
              contains(runbook, "TPLAT-044 section 7 item 5 is\nmet") &&
              !contains(runbook, "| Human sign-off | PENDING") &&
              !contains(runbook, "item 5 stays not met"),
          "pack: sign-off COMPLETE; TPLAT-044 section 7 item 5 met (DRYRUN-043-01 signed)");
}

// ---------------------------------------------------------------------------
// Documents
// ---------------------------------------------------------------------------

void test_documents(const std::filesystem::path& root)
{
    const std::string harness_spec =
        read_text(root / "docs" / "architecture" / "live-transport-harness-spec.md");
    check(contains(harness_spec, "consumes the core from the\n  sibling directory `../core`") &&
              !contains(harness_spec, "D:\\") && !contains(harness_spec, "D:/"),
          "harness spec: core consumed from ../core, no local absolute path");
    const std::string track =
        read_text(root / "docs" / "architecture" / "pre-live-hardening-and-prerequisites.md");
    check(contains(track, "**`LIMITED_LIVE` and `LIVE` remain NO-GO.**") &&
              contains(track, "## 4. TPLAT-067") && contains(track, "## 5. TPLAT-068") &&
              contains(track, "## 6. TPLAT-069") && contains(track, "## 7. TPLAT-070") &&
              contains(track, "## 8. TPLAT-071") &&
              contains(track, "## 9. TPLAT-065 stays BLOCKED"),
          "pre-live track: NO-GO restated; rows 067-071 scoped; 065 BLOCKED");
    check(contains(track, "Implemented by TPLAT-067") && contains(track, "`CLOCK_REGRESSION`"),
          "pre-live track: TPLAT-067 status recorded");
    // Section 5: the TPLAT-068 Gate 0 ruling (option (a)) and its rationale.
    const std::size_t s5 = track.find("## 5. TPLAT-068");
    const std::size_t s6 = track.find("## 6. TPLAT-069");
    const std::string section5 = s5 == std::string::npos || s6 == std::string::npos || s6 < s5
                                     ? std::string{}
                                     : track.substr(s5, s6 - s5);
    check(contains(section5, "**Ruling (TPLAT-068 Gate 0).** Option (a)") &&
              contains(section5, "`KillSwitchController::activate_on_trigger(cause, trading)`") &&
              contains(section5, "**One operator recovery.**") &&
              contains(section5, "**Cancel sweep on engine faults.**") &&
              contains(section5, "**Epoch fencing.**") &&
              contains(section5, "Implemented by TPLAT-068"),
          "pre-live track: section 5 records the option (a) ruling and its rationale");
    // Section 6: the TPLAT-069 Gate 0 ruling (second E6 path, ruling (a)).
    const std::size_t s7 = track.find("## 7. TPLAT-070");
    const std::string section6 = s6 == std::string::npos || s7 == std::string::npos || s7 < s6
                                     ? std::string{}
                                     : track.substr(s6, s7 - s6);
    check(contains(section6, "**Ruling (TPLAT-069 Gate 0).** Second path only") &&
              contains(section6, "F1 is resolved by ADR-0003 Addendum 2") &&
              contains(section6, "`FillDisposition::CONFLICT`") &&
              contains(section6, "`DUPLICATE_SUPPRESSED`") &&
              contains(section6, "Implemented by TPLAT-069"),
          "pre-live track: section 6 records the TPLAT-069 ruling");
    check(!contains(section6, "- [ ]"),
          "pre-live track: section 6 has no unticked acceptance criterion");
    // Section 7: the TPLAT-070 pack, COMPLETE at f06c580; every box ticked.
    const std::size_t s8 = track.find("## 8. TPLAT-071");
    const std::string section7 = s7 == std::string::npos || s8 == std::string::npos || s8 < s7
                                     ? std::string{}
                                     : track.substr(s7, s8 - s7);
    check(contains(section7, "**Status.** Implemented by TPLAT-070") &&
              contains(section7, "**Traceability.**") &&
              contains(section7, "TPLAT-044 section 7 item 5\nis met (DRYRUN-043-01 signed).") &&
              !contains(section7, "TPLAT-044 section 7 item 5 stays not met.") &&
              contains(section7, "| Signature rows present and empty | `operator-procedures.md` "
                                 "section 8.6;"),
          "pre-live track: section 7 records the TPLAT-070 pack and its traceability");
    check(!contains(section7, "- [ ]"),
          "pre-live track: section 7 has no unticked acceptance criterion");
    // Section 8: the TPLAT-071 record (ADR-0005), COMPLETE at 6077b07; every
    // box ticked.
    const std::size_t s9 = track.find("## 9. TPLAT-065");
    const std::string section8 = s8 == std::string::npos || s9 == std::string::npos || s9 < s8
                                     ? std::string{}
                                     : track.substr(s8, s9 - s8);
    check(contains(section8, "**Status.** Recorded by TPLAT-071") &&
              contains(section8, "`docs/adr/0005-out-of-tree-live-transport-harness-"
                                 "architecture.md`") &&
              contains(section8, "It authorizes no implementation;") &&
              contains(section8, "**Traceability.**") &&
              contains(section8, "| No source, CMake, or checker change that adds a transport |"),
          "pre-live track: section 8 records ADR-0005 and its traceability");
    check(!contains(section8, "- [ ]"),
          "pre-live track: section 8 has no unticked acceptance criterion");
    // ADR-0005: the out-of-tree harness boundary, ACCEPTED, authorizing no
    // implementation; no URI of any kind in it (ADR-0004 E3).
    const std::string adr5 = read_text(root / "docs" / "adr" /
                                       "0005-out-of-tree-live-transport-harness-architecture.md");
    check(contains(adr5, "# ADR-0005: Out-of-Tree Live Transport Harness") &&
              contains(adr5, "- **Status:** ACCEPTED (see Acceptance record). **This ADR "
                             "authorizes no\n  implementation.**") &&
              contains(adr5, "**NO-GO / BLOCKED\n  (fail closed)**"),
          "ADR-0005: ACCEPTED, authorizes no implementation, NO-GO restated");
    check(
        contains(adr5, "**H1. The harness lives in a separate repository, never in this one.**") &&
            contains(adr5, "`trading_platform::adapters::HttpTransportPort`") &&
            contains(adr5, "`trading_platform::adapters::SocketIoTransportPort`") &&
            contains(adr5, "`trading_platform::adapters::DhanFeedTransportPort`") &&
            contains(adr5, "**H3. The harness implements the three ports exactly as they are.**"),
        "ADR-0005: separate repository; the three ports implemented unchanged");
    check(contains(adr5, "**H5. TLS and certificate validation.**") &&
              contains(adr5, "Certificate revocation checking is on.") &&
              contains(adr5, "**H6. Timeouts and send-window fencing.**") &&
              contains(adr5, "**H7. Reconnection and backoff.**") &&
              contains(adr5, "**H8. Endpoints are injected at run time (ADR-0004 E3).**") &&
              contains(adr5, "**H9. Credentials are opaque handles (ADR-0004 E5).**") &&
              contains(adr5, "**H10. Redaction in telemetry and logs.**"),
          "ADR-0005: security, network, injection, and redaction requirements");
    const std::size_t h11 = adr5.find("**H11. Mandatory sequence");
    const std::size_t g1 =
        adr5.find("1. Pre-live hardening track complete: rows TPLAT-066 to TPLAT-071");
    const std::size_t g2 =
        adr5.find("2. DRYRUN-043-01 executed and signed by two different humans");
    const std::size_t g3 = adr5.find("3. Open questions Q01 to Q20 resolved and confirmed");
    const std::size_t g4 = adr5.find("4. A dedicated authorization ticket for TPLAT-065");
    check(h11 != std::string::npos && g1 != std::string::npos && g2 != std::string::npos &&
              g3 != std::string::npos && g4 != std::string::npos && h11 < g1 && g1 < g2 &&
              g2 < g3 && g3 < g4 && contains(adr5, "section 8.6"),
          "ADR-0005: H11 gate sequence in order");
    check(contains(adr5, "- Process note (TPLAT-078, 2026-10-03): Reconciles H11 with TPLAT-044\n"
                         "  Addendum 1"),
          "ADR-0005: TPLAT-078 process note reconciles H11 with Addendum 1");
    check(!contains(adr5, "://") && !contains(adr5, ".com") && !contains(adr5, "- [ ]"),
          "ADR-0005: no URI or host name; all criteria ticked");
    const std::string adr = read_text(
        root / "docs" / "adr" / "0004-phase-6-architecture-wire-adapters-and-transport-ports.md");
    // Addendum 1 ends where Addendum 2 (TPLAT-084) begins.
    const std::size_t at = adr.find("## Addendum 1:");
    const std::size_t at_a2 = adr.find("## Addendum 2:");
    const std::string addendum = at == std::string::npos ? std::string{}
                                 : at_a2 == std::string::npos || at_a2 < at
                                     ? adr.substr(at)
                                     : adr.substr(at, at_a2 - at);
    check(contains(addendum, "- **Status:** ACCEPTED") &&
              !contains(addendum, "RATIFICATION PENDING") && !contains(addendum, "- [ ]") &&
              contains(addendum, "REV-TPLAT-063-01") && contains(addendum, "eeba5c4"),
          "ADR-0004 Addendum 1: ACCEPTED, every criterion ticked");
    // TPLAT-084: Addendum 2 adds the XTS Market Data API as a secondary,
    // read-only source; failover only behind a switch that is off by default;
    // no host, path, or URI anywhere in the ADR (E3, ADR-0005 H8).
    const std::string addendum2_0004 =
        at_a2 == std::string::npos ? std::string{} : adr.substr(at_a2);
    check(
        contains(addendum2_0004,
                 "## Addendum 2: Symphony XTS Market Data API Translation (TPLAT-084)") &&
            contains(addendum2_0004, "- **Status:** ACCEPTED (TPLAT-084 committed as `b9f4178`") &&
            !contains(addendum2_0004, "PROPOSED") && !contains(addendum2_0004, "- [ ]") &&
            contains(addendum2_0004, "`SocketIoFrame` gains `attachments`") &&
            contains(addendum2_0004,
                     "**E1-A2. Offline XTS market-data translation is authorized.**") &&
            contains(addendum2_0004, "**E2-A2. Binary attachments on the Socket.IO port.**") &&
            contains(addendum2_0004, "**A2-3. Venue roles.**") &&
            contains(addendum2_0004, "| Execution | Symphony XTS Interactive API | Sole execution "
                                     "venue (unchanged) |") &&
            contains(addendum2_0004, "injected switch whose default is off") &&
            contains(addendum2_0004, "are never inferred\nfrom a packet") &&
            contains(addendum2_0004, "**E3, E4, E5, and E8 apply unchanged.**") &&
            contains(addendum2_0004, "**NO-GO / BLOCKED (fail closed)**"),
        "ADR-0004 Addendum 2 (TPLAT-084): decisions, venue roles, failover off by default; "
        "ACCEPTED at b9f4178 with every criterion ticked (TPLAT-085)");
    check(!contains(adr, "://") && !contains(adr, "/apibinarymarketdata") &&
              !contains(adr, "/marketdata") && !contains(adr, ".com") && !contains(adr, ".in:"),
          "ADR-0004: no URI, host name, or market-data path (E3, ADR-0005 H8)");
    check(contains(adr, "**E6 status (TPLAT-069): F1 resolved via ADR-0003 Addendum 2**"),
          "ADR-0004 E6: F1 resolved via ADR-0003 Addendum 2");
    const std::string adr3 =
        read_text(root / "docs" / "adr" / "0003-phase-5-architecture-and-broker-sandbox.md");
    const std::size_t at2 = adr3.find("## Addendum 2:");
    const std::string addendum2 = at2 == std::string::npos ? std::string{} : adr3.substr(at2);
    check(contains(addendum2, "`FillDisposition::CONFLICT`") &&
              contains(addendum2, "**A2-4. Residual risk, not closed by this addendum.**") &&
              contains(addendum2, "**NO-GO / BLOCKED (fail closed)**"),
          "ADR-0003 Addendum 2: conflict rule, residual risk, NO-GO restated");
    const std::string runbook = read_text(root / "docs" / "runbooks" / "operator-procedures.md");
    check(contains(runbook, "kill_switch::OperatorConsole") && contains(runbook, "TPLAT-064") &&
              contains(runbook, "| Human sign-off | COMPLETE") &&
              contains(runbook, "(section 8) is COMPLETE: two different humans ran the TPLAT-070 "
                                "pack") &&
              !contains(runbook, "| Human sign-off | PENDING"),
          "runbook: limitation 1 updated; DRYRUN-043-01 sign-off COMPLETE");
    check(contains(runbook, "journal time is monotonic (resolved by TPLAT-067)") &&
              !contains(runbook, "Clock jumps make journal times non-monotonic"),
          "runbook: limitation 3 records TPLAT-067");
    check(contains(runbook, "**Every halt sets the latch (TPLAT-068).**") &&
              contains(runbook, "including a halt the orchestration engine raised (TPLAT-068)") &&
              contains(runbook, "Since TPLAT-068 a halt raised by the orchestration engine"),
          "runbook: sections 5 and 6 and limitation 1 record the TPLAT-068 ruling");
    const std::string ks_header =
        read_text(root / "include" / "trading_platform" / "kill_switch" / "kill_switch.hpp");
    check(contains(ks_header, "include/trading_platform/runner/operator_console.hpp"),
          "kill_switch.hpp names the console's definition");
}

// ---------------------------------------------------------------------------
// Source scans
// ---------------------------------------------------------------------------

// The code of a source: comments removed (string literals kept).
std::string strip_comments(const std::string& text)
{
    std::string out;
    bool in_string = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (in_string) {
            out.push_back(ch);
            if (ch == '\\' && i + 1 < text.size()) {
                out.push_back(text[++i]);
            } else if (ch == '"') {
                in_string = false;
            }
            continue;
        }
        if (ch == '"') {
            in_string = true;
            out.push_back(ch);
        } else if (ch == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            while (i < text.size() && text[i] != '\n') {
                ++i;
            }
            out.push_back('\n');
        } else if (ch == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/')) {
                ++i;
            }
            ++i;
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

// Network headers and calls (ADR-0004 E4), ambient time, and assert: banned
// in every runner file, main.cpp included.
constexpr std::string_view network_time_assert_tokens[] = {
    "<winsock",         "winsock2",    "ws2tcpip",     "ws2_32",           "<winhttp",
    "winhttp.h",        "wininet",     "curl",         "WSAStartup",       "getaddrinfo",
    "gethostbyname",    "<sys/socket", "<netinet",     "<arpa/inet",       "boost/asio",
    "<chrono>",         "std::chrono", "system_clock", "steady_clock",     "<ctime>",
    "std::time(",       "::time(",     "SystemClock",  "system_clock.hpp", "GetSystemTime",
    "QueryPerformance", "<cassert>",   "assert(",      "<thread>",         "std::thread",
    "<random>",         "rand(",
};

// I/O and process control: banned in the library (main.cpp is the I/O edge).
constexpr std::string_view io_tokens[] = {
    "<fstream>",
    "<iostream>",
    "<cstdio>",
    "fopen",
    "CreateFile",
    "WriteFile",
    "ReadFile",
    "getenv",
    "printf",
    "std::cout",
    "std::cin",
    "std::exit",
    "std::abort",
    "throw ",
    "throw;",
    "file_journal",
    "recorded_market_data",
    "dhan_market_data",
    "adapter_system_clock",
    "const_cast",
};

// Network headers and calls, linker pragmas, and dynamic library loads:
// banned in every file under include/ and src/ (TPLAT-071; ADR-0005 H2).
constexpr std::string_view boundary_tokens[] = {
    "<winsock",    "winsock2",      "ws2tcpip",        "ws2_32",      "<winhttp",
    "winhttp.h",   "wininet",       "websocket.h",     "<sys/socket", "<netinet",
    "<arpa/inet",  "boost/asio",    "curl/",           "openssl/",    "WSAStartup",
    "getaddrinfo", "gethostbyname", "#pragma comment", "LoadLibrary", "GetProcAddress",
    "dlopen",
};

// CMake text with every comment removed (from '#' to the end of the line).
std::string strip_cmake_comments(const std::string& text)
{
    std::string out;
    bool comment = false;
    for (const char c : text) {
        if (c == '\n') {
            comment = false;
        } else if (c == '#') {
            comment = true;
        }
        if (!comment) {
            out.push_back(c);
        }
    }
    return out;
}

std::vector<std::string> tokens_in(const std::string& code,
                                   std::span<const std::string_view> tokens)
{
    std::vector<std::string> found;
    for (const std::string_view token : tokens) {
        if (code.find(token) != std::string::npos) {
            found.emplace_back(token);
        }
    }
    return found;
}

void test_source_scan(const std::filesystem::path& root)
{
    const auto inc = root / "include" / "trading_platform" / "runner";
    const auto src = root / "src" / "platform_runner";
    const std::filesystem::path library[] = {
        inc / "platform_runner.hpp", inc / "operator_console.hpp", src / "platform_runner.cpp",
        src / "operator_console.cpp"};
    for (const auto& file : library) {
        const std::string code = strip_comments(read_text(file));
        for (const std::string& token : tokens_in(code, network_time_assert_tokens)) {
            check(false, "scan: banned token '" + token + "' in " + file.string());
        }
        for (const std::string& token : tokens_in(code, io_tokens)) {
            check(false, "scan: I/O token '" + token + "' in " + file.string());
        }
        // The only send path is the kill-switch gate: no direct submit or
        // cancel call (kill_switch_test counts the submit calls).
        check(!contains(code, ".submit(") && !contains(code, "->submit(") &&
                  !contains(code, ".request_cancel(") && !contains(code, "->request_cancel("),
              "scan: no direct send or cancel call in " + file.string());
    }
    const std::string main_code = strip_comments(read_text(src / "main.cpp"));
    for (const std::string& token : tokens_in(main_code, network_time_assert_tokens)) {
        check(false, "scan: banned token '" + token + "' in main.cpp");
    }
    check(contains(main_code, "d::ManualClock clock{"), "scan: main.cpp uses a ManualClock");
    check(contains(main_code, "https://loopback.invalid") && !contains(main_code, ".com\"") &&
              !contains(main_code, ".com/") && !contains(main_code, "wss:"),
          "scan: main.cpp names only an RFC 2606 reserved placeholder host");

    // No production header gains a submit() declaration (execution_port_test
    // counts them); the refusing port lives in the source.
    for (const auto& header : {inc / "platform_runner.hpp", inc / "operator_console.hpp"}) {
        check(!contains(strip_comments(read_text(header)), "submit("),
              "scan: no submit( in " + header.string());
    }
    // The console is the one OperatorConsole definition and the one caller of
    // OperatorAuthority::grant (kill_switch_test exempts exactly these files).
    std::size_t definitions = 0;
    std::size_t grants = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            const std::string code = strip_comments(read_text(it->path()));
            definitions += contains(code, "class OperatorConsole {") ? 1u : 0u;
            grants += contains(code, "OperatorAuthority::grant(") ? 1u : 0u;
        }
    }
    check(definitions == 1u &&
              contains(read_text(inc / "operator_console.hpp"), "class OperatorConsole {"),
          "scan: one OperatorConsole definition, in operator_console.hpp");
    check(grants == 1u &&
              contains(read_text(src / "operator_console.cpp"), "OperatorAuthority::grant("),
          "scan: one grant() call, in operator_console.cpp");

    // The targets link no network library (the dependency checker enforces
    // the same on the build graph).
    const std::string cmake = read_text(src / "CMakeLists.txt");
    for (const std::string_view lib : {"ws2_32", "wsock32", "winhttp", "wininet", "curl", "httpapi",
                                       "websocket", "ssl", "adapter_system_clock"}) {
        check(!contains(cmake, std::string{"        "} + std::string{lib} + "\n"),
              "scan: runner targets do not link " + std::string{lib});
    }

    // Out-of-tree harness boundary (TPLAT-071; ADR-0005 H1, H2): no
    // submodule; no CMake file pulls an outside source; no network header,
    // linker pragma, or dynamic library load anywhere under include/ or src/
    // (the dependency checker sees CMake link edges only).
    check(!std::filesystem::exists(root / ".gitmodules"), "boundary: no .gitmodules");
    std::vector<std::filesystem::path> cmake_files{root / "CMakeLists.txt"};
    std::size_t tree_files = 0;
    for (const auto& dir : {root / "include", root / "src", root / "tests"}) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            if (!it->is_regular_file()) {
                continue;
            }
            const auto ext = it->path().extension();
            if (it->path().filename() == "CMakeLists.txt" || ext == ".cmake") {
                cmake_files.push_back(it->path());
            }
            if (dir == root / "tests" || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            ++tree_files;
            const std::string code = strip_comments(read_text(it->path()));
            for (const std::string& token : tokens_in(code, boundary_tokens)) {
                check(false, "boundary: token '" + token + "' in " + it->path().string());
            }
        }
    }
    check(tree_files >= 50u && cmake_files.size() >= 20u,
          "boundary: the tree scan saw the sources and CMake files");
    for (const auto& file : cmake_files) {
        const std::string text = strip_cmake_comments(read_text(file));
        check(!contains(text, "FetchContent") && !contains(text, "ExternalProject") &&
                  !contains(text, "find_package") && !contains(text, "../"),
              "boundary: no outside source in " + file.string());
        for (std::size_t at = text.find("add_subdirectory("); at != std::string::npos;
             at = text.find("add_subdirectory(", at + 1)) {
            const std::string arg = text.substr(at + 17, text.find(')', at) - at - 17);
            check(arg.starts_with("src/") || arg == "tests",
                  "boundary: add_subdirectory(" + arg + ") stays in the tree");
        }
    }

    // Positive controls.
    check(tokens_in("#pragma comment(lib, \"x.lib\")\nLoadLibraryW(n);", boundary_tokens).size() ==
              2u,
          "boundary scan detects a linker pragma and a dynamic load (positive control)");
    check(contains(strip_cmake_comments("include(FetchContent) # x\n"), "FetchContent") &&
              !contains(strip_cmake_comments("# FetchContent\n"), "FetchContent"),
          "CMake comment stripping (positive control)");
    check(!tokens_in("std::chrono::system_clock::now(); assert(x);", network_time_assert_tokens)
               .empty(),
          "scan detects time and asserts (positive control)");
    check(
        !tokens_in("#include <winsock2.h>\nWSAStartup(v, &d);", network_time_assert_tokens).empty(),
        "scan detects network headers (positive control)");
    check(!tokens_in(strip_comments(
                         read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp")),
                     io_tokens)
               .empty(),
          "scan detects file I/O (positive control)");
    check(strip_comments("int x; // std::chrono\n/* <thread> */ int y;") == "int x; \n int y;",
          "comment stripping (positive control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: platform_runner_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_startup_paper();
    test_startup_shadow_zero_sends();
    test_paper_order_flow();
    test_emergency_halt();
    test_recovery();
    test_no_live_path();
    test_fail_closed();
    test_engine_halt_parity();
    test_dhan_feed_gap();
    test_self_tests();
    test_startup_refusals();
    test_status();
    test_session();
    test_walkthrough_pack(root);
    test_documents(root);
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("platform_runner_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
