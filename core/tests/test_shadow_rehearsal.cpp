// End-to-end SHADOW rehearsal on recorded data (TPLAT-042): a full synthetic
// trading day (open to close, three instruments, a recording parsed by
// adapter_recorded_market_data) runs through shadow::ShadowRunner with the
// real RiskEngine, kill switch, reconciliation engine, and observability
// collector. Checked: the start-up path BOOT -> SELF_TEST -> DATA_WARMUP ->
// RECONCILING (MATCH) -> SHADOW by an operator's HUMAN_ENABLE; zero sends
// (the runner's port is never called, the journal holds no execution request
// or order event, and every approved request is withheld); every decision
// against an independent oracle; bit-for-bit replay of the journal through
// replay::ReplayEngine (equal decision digests) with negative controls; a
// deterministic decision report; fault injection (market staleness, operator
// kill, journal write failure, clock jump) failing closed to HALTED with
// later intents rejected (RMS_TRADING_DISABLED first, RMS_KILL_SWITCH also
// recorded) and still zero sends; start-up failures; compile-time properties;
// and source scans (no ambient time, I/O, network, threads, asserts, or send
// path; noexcept API). Self-contained and offline; no external test framework.
//
// Usage: shadow_rehearsal_test <repository root>
// The repository root is used only to scan the sources. All market data,
// configs, and journals are synthetic and built in memory; the test writes no
// files. Checks are runtime code and are unaffected by NDEBUG (ADR-0002
// decision 7).

#include <trading_platform/adapters/recorded_market_data.hpp>
#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/memory_journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/execution/execution_port.hpp>
#include <trading_platform/kill_switch/kill_switch.hpp>
#include <trading_platform/market_data/market_data_port.hpp>
#include <trading_platform/observability/observability.hpp>
#include <trading_platform/reconciliation/reconciliation_engine.hpp>
#include <trading_platform/replay/replay_engine.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/rms/risk_config.hpp>
#include <trading_platform/rms/risk_engine.hpp>
#include <trading_platform/shadow/shadow_runner.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace a = trading_platform::audit;
namespace ad = trading_platform::adapters;
namespace d = trading_platform::domain;
namespace ex = trading_platform::execution;
namespace ks = trading_platform::kill_switch;
namespace md = trading_platform::market_data;
namespace obs = trading_platform::observability;
namespace r = trading_platform::rms;
namespace rc = trading_platform::reconciliation;
namespace rp = trading_platform::replay;
namespace sh = trading_platform::shadow;

namespace {

using AT = d::AuditEventType;
using Cause = d::FailClosedCause;
using Code = d::RejectionCode;
using G = d::GlobalTradingState;
using State = d::ReachableTradingState;
using SE = sh::ShadowError;
using Bytes = std::vector<std::uint8_t>;

// ---------------------------------------------------------------------------
// Check harness
// ---------------------------------------------------------------------------

int g_failures = 0;
int g_checks = 0;

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
    }
}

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

std::size_t count_of(const std::string& text, std::string_view needle)
{
    std::size_t n = 0;
    for (std::size_t pos = text.find(needle); pos != std::string::npos;
         pos = text.find(needle, pos + needle.size())) {
        ++n;
    }
    return n;
}

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

using Runner = sh::ShadowRunner;

// One runner per session: no copies, no moves.
static_assert(!std::is_copy_constructible_v<Runner>);
static_assert(!std::is_copy_assignable_v<Runner>);
static_assert(!std::is_move_constructible_v<Runner>);
static_assert(!std::is_move_assignable_v<Runner>);
static_assert(!std::is_default_constructible_v<Runner>);
static_assert(std::is_nothrow_constructible_v<
              Runner, sh::ShadowConfig, a::JournalWriter&, const d::Clock&, md::MarketDataPort&,
              sh::IntentSource&, ks::SecondarySink&, obs::AlertSink*>);
// No execution port can be handed to the runner (zero sends by construction;
// the source scan below checks the declarations).
static_assert(!std::is_constructible_v<Runner, sh::ShadowConfig, a::JournalWriter&, const d::Clock&,
                                       md::MarketDataPort&, sh::IntentSource&, ks::SecondarySink&,
                                       obs::AlertSink*, ex::ExecutionPort&>);
static_assert(!std::is_constructible_v<Runner, sh::ShadowConfig, a::JournalWriter&, const d::Clock&,
                                       md::MarketDataPort&, ex::ExecutionPort&, ks::SecondarySink&,
                                       obs::AlertSink*>);
// Every member is noexcept.
static_assert(noexcept(std::declval<Runner&>().start()));
static_assert(
    noexcept(std::declval<Runner&>().on_market_event(std::declval<const d::MarketEvent&>())));
static_assert(noexcept(std::declval<Runner&>().heartbeat()));
static_assert(noexcept(
    std::declval<Runner&>().reconcile(std::declval<const std::optional<rc::StateView>&>())));
static_assert(noexcept(std::declval<Runner&>().human_enable(d::OperatorId{1})));
static_assert(noexcept(std::declval<Runner&>().operator_kill(d::OperatorId{1}, "x")));
static_assert(noexcept(std::declval<const Runner&>().report()));
static_assert(noexcept(std::declval<const Runner&>().submits()));
static_assert(noexcept(std::declval<const Runner&>().cancels()));
static_assert(noexcept(std::declval<const Runner&>().summary()));
static_assert(noexcept(std::declval<const Runner&>().decisions()));
static_assert(noexcept(std::declval<const Runner&>().trading_state()));
static_assert(noexcept(std::declval<const Runner&>().kill_switch_active()));
// The trading state machine is exposed read-only.
static_assert(std::is_same_v<decltype(std::declval<const Runner&>().trading_state_machine()),
                             const d::TradingStateMachine&>);
static_assert(std::is_same_v<decltype(std::declval<const Runner&>().observability()),
                             const obs::ObservabilityCollector&>);
// The port is an execution port that the runner owns; it is never exposed.
static_assert(std::is_base_of_v<ex::ExecutionPort, sh::ShadowExecutionPort>);
static_assert(std::is_final_v<sh::ShadowExecutionPort>);
// Reported numbers never move.
static_assert(static_cast<int>(SE::NOT_STARTED) == 0 && static_cast<int>(SE::FAIL_CLOSED) == 8 &&
              static_cast<int>(SE::IDENTITY_EXHAUSTED) == 11 && sh::shadow_error_count == 12);
static_assert(sh::market_event_format_version == 1 && sh::market_event_payload_bytes == 83);
static_assert(sh::rejection_code_count == 22);

// ---------------------------------------------------------------------------
// The synthetic day
// ---------------------------------------------------------------------------

constexpr std::int64_t millisecond = 1'000'000;
constexpr std::int64_t second = 1'000 * millisecond;
constexpr std::int64_t minute = 60 * second;
constexpr std::int64_t hour = 60 * minute;
// 2026-01-05T00:00:00Z. The session is 03:45Z-10:00Z (09:15-15:30 IST).
constexpr std::int64_t day_start = 1'767'571'200 * second;
constexpr std::int64_t approval_time = day_start + 2 * hour;   // 02:00Z
constexpr std::int64_t effective_time = day_start + 3 * hour;  // 03:00Z
constexpr std::int64_t boot_time = day_start + 3 * hour + 35 * minute;
constexpr std::int64_t session_open = day_start + 3 * hour + 45 * minute;
constexpr std::int64_t session_close = day_start + 10 * hour;
constexpr std::int64_t slot_ns = 60 * second;
constexpr std::size_t slot_count =
    static_cast<std::size_t>((session_close - session_open) / slot_ns);
static_assert(slot_count == 375);

constexpr std::array<std::uint64_t, 3> instruments{101, 102, 103};
constexpr std::array<std::int64_t, 3> base_units{1'000'000, 2'500'000, 15'000'000};
constexpr std::int64_t tick_units = 500;                         // 0.05
constexpr std::size_t events_per_slot = instruments.size() * 3;  // BID, ASK, TRADE each.

constexpr d::ProducerId runner_producer{21};
constexpr d::ProducerId config_producer{22};
constexpr d::ProducerId kill_producer{23};
constexpr d::ProducerId rms_producer{24};
constexpr d::ProducerId recon_producer{25};
constexpr d::ProducerId feed_producer{26};
constexpr d::ProducerId adapter_producer{27};
constexpr d::ProducerId venue_producer{28};
constexpr d::OperatorId shadow_operator{7'001};
constexpr std::uint64_t first_client_order_id = 90'000;

std::int64_t trade_units(std::size_t k, std::size_t slot)
{
    const auto step = static_cast<std::int64_t>((slot * 37u + k * 13u) % 41u) - 20;
    return base_units[k] + step * tick_units;
}

std::string decimal(std::int64_t units)
{
    char buffer[48];
    std::snprintf(buffer, sizeof buffer, "%lld.%04lld", static_cast<long long>(units / 10'000),
                  static_cast<long long>(units % 10'000));
    return buffer;
}

// Receive time of event j (0 BID, 1 ASK, 2 TRADE) of instrument k in a slot.
std::int64_t receive_ns(std::size_t slot, std::size_t k, std::size_t j)
{
    return session_open + static_cast<std::int64_t>(slot) * slot_ns +
           static_cast<std::int64_t>(k * 3u + j) * millisecond;
}

// The day as recording text (adapters::parse_recording format).
std::string recording_text()
{
    std::string text = "# TPLAT-042 synthetic session 2026-01-05 03:45Z-10:00Z; placeholder data\n";
    std::array<std::uint64_t, 3> feed_sequence{0, 0, 0};
    static constexpr const char* types[] = {"BEST_BID", "BEST_ASK", "TRADE"};
    for (std::size_t slot = 0; slot < slot_count; ++slot) {
        for (std::size_t k = 0; k < instruments.size(); ++k) {
            const std::int64_t trade = trade_units(k, slot);
            const std::int64_t prices[] = {trade - tick_units, trade + tick_units, trade};
            for (std::size_t j = 0; j < 3; ++j) {
                const std::int64_t received = receive_ns(slot, k, j);
                text += std::to_string(++feed_sequence[k]) + "," + std::to_string(instruments[k]) +
                        "," + types[j] + "," + decimal(prices[j]) + ",100," +
                        std::to_string(received - millisecond) + "," + std::to_string(received) +
                        "\n";
            }
        }
    }
    return text;
}

// The recording parsed, then each tick as the MarketEvent a feed handler
// would produce.
std::vector<d::MarketEvent> day_events()
{
    const ad::ParsedRecording parsed = ad::parse_recording(recording_text());
    check(parsed.has_value(), "the synthetic recording parses");
    std::vector<d::MarketEvent> events;
    if (!parsed.has_value()) {
        return events;
    }
    std::uint64_t id = 0;
    for (const ad::RecordedTick& tick : parsed.ticks()) {
        ++id;
        const auto header = d::ContractHeader::create(d::ContractId{id}, feed_producer,
                                                      d::SequenceNumber{id}, tick.receive_time);
        const auto event = d::MarketEvent::create(header.value(), tick.instrument, tick.type,
                                                  tick.price, tick.size, tick.exchange_time,
                                                  tick.receive_time, tick.feed_sequence);
        if (event.has_value()) {
            events.push_back(event.value());
        }
    }
    check(events.size() == parsed.ticks().size(), "every tick becomes a MarketEvent");
    return events;
}

const std::vector<d::MarketEvent>& the_day()
{
    static const std::vector<d::MarketEvent> events = day_events();
    return events;
}

// ---------------------------------------------------------------------------
// The risk config (synthetic placeholder values)
// ---------------------------------------------------------------------------

r::RiskConfig base_config(State mode)
{
    r::RiskConfig c;
    c.version = d::ConfigVersion::create("RISK-SHADOW-42");
    c.schema_version = 1u;
    c.mode = mode;
    c.effective_from = d::Timestamp{effective_time};
    c.change_record_id = r::ChangeRecordId::create("CR-2026-0420");
    c.allowed_modes = std::vector<State>{mode};
    c.allowed_instruments = std::vector<d::InstrumentId>{d::InstrumentId{instruments[0]},
                                                         d::InstrumentId{instruments[1]},
                                                         d::InstrumentId{instruments[2]}};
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

std::string config_text(State mode = State::SHADOW)
{
    const std::string_view mode_text = mode == State::SHADOW ? "SHADOW" : "PAPER";
    std::string text = "# TPLAT-042 rehearsal config; synthetic placeholder values only.\n";
    const std::pair<std::string_view, std::string> fields[] = {
        {"schema_version", "1"},
        {"config_version", "RISK-SHADOW-42"},
        {"checksum", hex(*base_config(mode).checksum)},
        {"mode", std::string{mode_text}},
        {"effective_from", "2026-01-05T03:00:00Z"},
        {"change_record_id", "CR-2026-0420"},
        {"allowed_modes", "[" + std::string{mode_text} + "]"},
        {"allowed_instruments", "[101, 102, 103]"},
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

r::ApprovalIdentity who(std::string_view name) { return *r::ApprovalIdentity::create(name); }

r::ConfigApprovalRecord approval(State mode = State::SHADOW,
                                 std::string_view approver = "approver-b")
{
    const r::RiskConfig c = base_config(mode);
    return r::ConfigApprovalRecord{*c.version,      *c.checksum,   *c.change_record_id,
                                   who("author-a"), who(approver), d::Timestamp{approval_time}};
}

sh::ShadowConfig shadow_config(State mode = State::SHADOW)
{
    return sh::ShadowConfig{
        {d::InstrumentId{instruments[0]}, d::InstrumentId{instruments[1]},
         d::InstrumentId{instruments[2]}},
        config_text(mode),
        approval(mode),
        r::MarginView{*d::Money::parse("1000000"), *d::Money::parse("100")},
        d::Duration{120 * second},
        d::Duration{hour},
        rc::ReconciliationPolicy{d::Duration{5 * second}},
        *obs::ObservabilityConfig::create(d::Duration{30 * second}, d::Duration{90 * second}),
        sh::ShadowIdentity{
            runner_producer,
            config_producer,
            kill_producer,
            d::ContractId{500'000},
            d::IntentId{1},
            r::EngineIdentity{rms_producer, d::ContractId{1'000'000}, d::SequenceNumber{1},
                              d::RiskDecisionId{70'000}, d::OrderId{first_client_order_id}},
            rc::EngineIdentity{recon_producer, d::ContractId{2'000'000}, d::SequenceNumber{1}},
        },
    };
}

// ---------------------------------------------------------------------------
// The strategy and its oracle
// ---------------------------------------------------------------------------

// Proposes on every third snapshot of an instrument (the TRADE of each slot):
// alternating BUY and SELL, 10 at the last price; every 7th proposal at twice
// the price (RMS_PRICE_BAND), every 11th for 5,000 (RMS_ORDER_SIZE), and
// every 13th a MARKET order.
class ToyStrategy final : public sh::IntentSource {
  public:
    std::optional<sh::IntentProposal> propose(const d::MarketState& state) noexcept override
    {
        ++calls_;
        const std::uint64_t id = state.instrument().value();
        if (id < instruments.front() || id > instruments.back()) {
            return std::nullopt;
        }
        const std::uint64_t n = ++per_instrument_[id - instruments.front()];
        if (n % 3u != 0u || !state.last_valid_price()) {
            return std::nullopt;
        }
        ++proposals_;
        const std::int64_t last = state.last_valid_price()->units();
        sh::IntentProposal p{d::StrategyId{5},
                             proposals_ % 2u == 0u ? d::Side::SELL : d::Side::BUY,
                             d::Quantity{10},
                             d::OrderType::LIMIT,
                             d::Price::from_units(last),
                             d::TimeInForce::DAY};
        if (proposals_ % 7u == 0u) {
            p.limit_price = d::Price::from_units(last * 2);
        }
        if (proposals_ % 11u == 0u) {
            p.quantity = d::Quantity{5'000};
        }
        if (proposals_ % 13u == 0u) {
            p.order_type = d::OrderType::MARKET;
            p.limit_price = std::nullopt;
        }
        return p;
    }

    std::uint64_t calls() const { return calls_; }
    std::uint64_t proposals() const { return proposals_; }

  private:
    std::uint64_t calls_ = 0;
    std::uint64_t proposals_ = 0;
    std::array<std::uint64_t, 3> per_instrument_{};
};

// The primary code RMS must give the p-th proposal (1-based) in SHADOW with
// fresh, valid data; nullopt for an approval.
std::optional<Code> oracle(std::uint64_t p)
{
    const bool market = p % 13u == 0u;
    if (!market && p % 7u == 0u) {
        return Code::RMS_PRICE_BAND;  // Stage 4 comes before order size.
    }
    if (p % 11u == 0u) {
        return Code::RMS_ORDER_SIZE;
    }
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// A session
// ---------------------------------------------------------------------------

class RecordingSecondary final : public ks::SecondarySink {
  public:
    void record_emergency(const ks::EmergencyRecord& record) noexcept override
    {
        try {
            records.push_back(record);
        } catch (...) {
            ++dropped;
        }
    }

    std::vector<ks::EmergencyRecord> records;
    std::uint64_t dropped = 0;
};

// Delegates to the recorded source; once `failing` is set, every event is
// refused with the latching ADAPTER_FAILED (a failed feed).
class FailablePort final : public md::MarketDataPort {
  public:
    explicit FailablePort(md::MarketDataPort& inner) : inner_{inner} {}

    std::optional<md::MarketDataError> subscribe(d::InstrumentId instrument) noexcept override
    {
        return inner_.subscribe(instrument);
    }
    std::optional<md::MarketDataError> on_event(const d::MarketEvent& event) noexcept override
    {
        if (failing) {
            return md::MarketDataError::ADAPTER_FAILED;
        }
        return inner_.on_event(event);
    }
    md::MarketStateResult snapshot(d::InstrumentId instrument) noexcept override
    {
        return inner_.snapshot(instrument);
    }

    bool failing = false;

  private:
    md::MarketDataPort& inner_;
};

struct Session {
    a::MemoryJournal journal;
    d::ManualClock clock{d::Timestamp{boot_time}};
    ToyStrategy strategy;
    RecordingSecondary secondary;
    obs::RecordingAlertSink alerts;
    std::optional<ad::RecordedMarketDataAdapter> market;
    std::optional<FailablePort> port;
    std::optional<sh::ShadowRunner> runner;
    std::size_t next_event = 0;
};

std::unique_ptr<Session> make_session(sh::ShadowConfig config = shadow_config())
{
    auto s = std::make_unique<Session>();
    s->market = ad::RecordedMarketDataAdapter::create(
        s->clock,
        ad::RecordedMarketDataIdentity{adapter_producer, d::ContractId{3'000'000},
                                       d::SequenceNumber{1}},
        d::Duration{90 * second});
    check(s->market.has_value(), "recorded market-data adapter created");
    s->port.emplace(*s->market);
    s->runner.emplace(std::move(config), s->journal, s->clock, *s->port, s->strategy, s->secondary,
                      &s->alerts);
    return s;
}

// The clock moves to the event's receive time (never backward), then the
// event is offered.
std::optional<SE> feed(Session& s, const d::MarketEvent& event)
{
    if (event.receive_time() > s.clock.peek()) {
        s.clock.set_time(event.receive_time());
    }
    return s.runner->on_market_event(event);
}

// Feeds whole slots [next slot, last_slot] with a heartbeat after each slot.
// Returns the number of calls that did not return nullopt.
std::size_t feed_slots(Session& s, std::size_t last_slot)
{
    const auto& day = the_day();
    std::size_t errors = 0;
    while (s.next_event < day.size() && s.next_event / events_per_slot <= last_slot) {
        if (feed(s, day[s.next_event]).has_value()) {
            ++errors;
        }
        ++s.next_event;
        if (s.next_event % events_per_slot == 0) {
            if (s.runner->heartbeat().has_value()) {
                ++errors;
            }
        }
    }
    return errors;
}

rc::StateView venue_view(const Session& s)
{
    return rc::StateView{venue_producer, s.clock.peek(), {}, {}};
}

// start(), warm-up on slot 0, MATCH, and the operator's enable.
bool bring_to_shadow(Session& s, std::string_view label)
{
    const std::string l{label};
    check(s.runner->trading_state() == G::BOOT, l + ": runner starts in BOOT");
    const auto started = s.runner->start();
    check(!started.has_value(), l + ": start() succeeds");
    check(s.runner->trading_state() == G::DATA_WARMUP, l + ": start() ends in DATA_WARMUP");
    // Warm-up completes only once every instrument has a valid snapshot: at
    // the last instrument's first TRADE, the slot's last event.
    const auto& day = the_day();
    bool waits = true;
    for (std::size_t i = 0; i + 1 < events_per_slot; ++i) {
        waits =
            waits && !feed(s, day[i]).has_value() && s.runner->trading_state() == G::DATA_WARMUP;
    }
    check(waits, l + ": still DATA_WARMUP until every instrument is valid");
    s.next_event = events_per_slot - 1;
    check(feed_slots(s, 0) == 0, l + ": warm-up slot is accepted");
    check(s.runner->trading_state() == G::RECONCILING, l + ": warm-up completes to RECONCILING");
    check(s.strategy.calls() == 0, l + ": no intent is proposed before SHADOW");
    const auto reconciled = s.runner->reconcile(venue_view(s));
    check(!reconciled.has_value() && s.runner->trading_state_machine().reconciliation_matched(),
          l + ": reconciliation MATCH recorded");
    check(s.runner->trading_state() == G::RECONCILING, l + ": MATCH alone enables nothing");
    const auto enabled = s.runner->human_enable(shadow_operator);
    check(!enabled.has_value() && s.runner->trading_state() == G::SHADOW,
          l + ": the operator's HUMAN_ENABLE reaches SHADOW");
    return s.runner->trading_state() == G::SHADOW;
}

std::vector<a::JournalRecord> records_of(const a::MemoryJournal& journal)
{
    auto records = journal.read_all();
    check(records.has_value(), "journal verifies");
    return records.has_value() ? records.value() : std::vector<a::JournalRecord>{};
}

std::size_t records_of_type(const std::vector<a::JournalRecord>& records, AT type)
{
    return static_cast<std::size_t>(
        std::count_if(records.begin(), records.end(),
                      [type](const a::JournalRecord& rec) { return rec.type == type; }));
}

void check_zero_sends(const Session& s, std::string_view label)
{
    const std::string l{label};
    check(s.runner->submits() == 0, l + ": zero submits to the execution port");
    check(s.runner->cancels() == 0, l + ": zero cancels to the execution port");
    const auto records = records_of(s.journal);
    check(records_of_type(records, AT::EXECUTION_REQUEST) == 0,
          l + ": no EXECUTION_REQUEST record in the journal");
    check(records_of_type(records, AT::ORDER_EVENT) == 0, l + ": no ORDER_EVENT record");
    check(records_of_type(records, AT::ORDER_STATE_TRANSITION) == 0,
          l + ": no ORDER_STATE_TRANSITION record");
    check(s.runner->summary().requests_withheld == s.runner->summary().approvals,
          l + ": every approved request was withheld");
}

// ---------------------------------------------------------------------------
// Replay
// ---------------------------------------------------------------------------

class BytesReader final : public a::JournalReader {
  public:
    explicit BytesReader(Bytes bytes) : bytes_{std::move(bytes)} {}

    [[nodiscard]] a::JournalResult<std::vector<a::JournalRecord>> read_all() const noexcept override
    {
        return a::verify_journal(std::span<const std::uint8_t>{bytes_});
    }

  private:
    Bytes bytes_;
};

d::TradingStateMachine replay_host()
{
    auto host = d::TradingStateMachine::start(d::StartupMode::REPLAY, d::Timestamp{0});
    (void)host.apply(d::TradingInput::signal(d::TradingEvent::CONFIG_LOADED, d::Timestamp{0}));
    (void)host.apply(d::TradingInput::signal(d::TradingEvent::SELF_TESTS_PASSED, d::Timestamp{0}));
    check(host.reachable_state() == State::REPLAY, "replay host reaches REPLAY");
    return host;
}

rp::ReplayResult replay(const a::JournalReader& reader, const a::JournalHead& head,
                        std::string_view text)
{
    d::ManualClock clock{d::Timestamp{boot_time}};
    const d::TradingStateMachine host = replay_host();
    rp::ReplayEngine engine{reader, clock, host};
    return engine.run(rp::ReplayRequest{
        head, text,
        rp::BuildIdentity{"0000000000000000000000000000000000000000", "MSVC TPLAT-042 rehearsal"}});
}

void check_replay_matches(const Session& s, std::string_view label)
{
    const std::string l{label};
    const auto result = replay(s.journal, s.journal.head(), config_text());
    check(result.has_value(), l + ": the journal replays");
    if (!result.has_value()) {
        std::fprintf(stderr, "  replay error %.*s at record %llu\n",
                     static_cast<int>(rp::to_string(result.failure().error).size()),
                     rp::to_string(result.failure().error).data(),
                     static_cast<unsigned long long>(result.failure().record_number));
        return;
    }
    const rp::ReplayReport& report = result.value();
    const sh::ShadowSummary& summary = s.runner->summary();
    check(report.records == s.journal.head().record_count, l + ": replay read every record");
    check(report.head == s.journal.head(), l + ": replay ends at the journal head");
    check(report.evaluations == summary.evaluations, l + ": every evaluation re-evaluated");
    check(report.approvals == summary.approvals, l + ": replayed approvals equal");
    check(report.rejections == summary.rejections, l + ": replayed rejections equal");
    check(report.recorded_decisions_digest == report.replayed_decisions_digest,
          l + ": decision digests equal bit for bit");
    check(!report.recorded_decisions_digest.is_zero(), l + ": the decision digest is not zero");
    check(s.runner->active_config().has_value() &&
              report.config == s.runner->active_config()->record,
          l + ": replay bound the activated config");
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

void test_recording_shape()
{
    const auto& day = the_day();
    check(day.size() == slot_count * events_per_slot, "the day has every tick (3,375)");
    check(day.size() >= 1'000, "1,000+ ticks");
    check(!day.empty() && day.front().receive_time() == d::Timestamp{session_open},
          "first tick at the open");
    check(!day.empty() && day.back().receive_time() < d::Timestamp{session_close} &&
              day.back().receive_time() >= d::Timestamp{session_close - slot_ns},
          "last tick in the final minute before the close");
    bool ordered = true;
    for (std::size_t i = 1; i < day.size(); ++i) {
        ordered = ordered && day[i - 1].receive_time() < day[i].receive_time();
    }
    check(ordered, "ticks in strictly increasing receive time");
    for (const std::uint64_t id : instruments) {
        const auto n = std::count_if(day.begin(), day.end(), [id](const d::MarketEvent& e) {
            return e.instrument().value() == id;
        });
        check(static_cast<std::size_t>(n) == slot_count * 3, "each instrument ticks all day");
    }
}

struct DayRun {
    std::unique_ptr<Session> session;
    std::string report;
};

DayRun run_full_day()
{
    DayRun run{make_session(), {}};
    Session& s = *run.session;
    bring_to_shadow(s, "full day");
    check(feed_slots(s, slot_count - 1) == 0,
          "full day: every SHADOW event and heartbeat accepted");
    check(s.next_event == the_day().size(), "full day: every tick offered");
    const auto report = s.runner->report();
    check(report.has_value(), "full day: report produced");
    run.report = report.value_or("");
    return run;
}

void test_full_day()
{
    DayRun run = run_full_day();
    Session& s = *run.session;
    const sh::ShadowSummary& summary = s.runner->summary();
    const auto& day = the_day();

    check(s.runner->trading_state() == G::SHADOW, "full day: still SHADOW at the close");
    check(!s.runner->kill_switch_active(), "full day: kill switch never set");
    check(summary.market_events == day.size(), "full day: every event offered");
    check(summary.market_events_applied == day.size(), "full day: every event applied");
    check(summary.market_events_refused == 0, "full day: no event refused");
    check(summary.fail_closed_activations == 0 && summary.journal_failures == 0 &&
              summary.internal_failures == 0,
          "full day: no fail-closed activation, journal failure, or internal failure");

    // Decisions against the oracle.
    const std::uint64_t proposals = (slot_count - 1) * instruments.size();
    check(s.strategy.proposals() == proposals, "full day: one proposal per instrument per slot");
    check(summary.intents_proposed == proposals && summary.evaluations == proposals,
          "full day: every proposal evaluated");
    std::uint64_t expected_approvals = 0;
    std::array<std::uint64_t, sh::rejection_code_count> expected_by_code{};
    for (std::uint64_t p = 1; p <= proposals; ++p) {
        const auto code = oracle(p);
        if (!code) {
            ++expected_approvals;
            continue;
        }
        for (std::size_t i = 0; i < d::all_rejection_codes.size(); ++i) {
            if (d::all_rejection_codes[i] == *code) {
                ++expected_by_code[i];
            }
        }
    }
    check(summary.approvals == expected_approvals, "full day: approvals match the oracle");
    check(summary.rejections == proposals - expected_approvals,
          "full day: rejections match the oracle");
    check(summary.rejections_by_primary_code == expected_by_code,
          "full day: rejections by primary code match the oracle");
    check(summary.evaluation_failures == 0 && summary.proposals_invalid == 0,
          "full day: no evaluation failure or invalid proposal");
    check(expected_approvals > 0 && proposals - expected_approvals > 0,
          "full day: the day has both approvals and rejections");

    const auto& decisions = s.runner->decisions();
    check(decisions.size() == proposals, "full day: one decision record per evaluation");
    bool each_matches = decisions.size() == proposals;
    std::uint64_t next_withheld = first_client_order_id;
    for (std::size_t i = 0; i < decisions.size() && each_matches; ++i) {
        const sh::ShadowDecision& dec = decisions[i];
        const auto code = oracle(i + 1u);
        each_matches =
            dec.trading_state == G::SHADOW && dec.intent.value() == i + 1u &&
            dec.primary_code == code &&
            (code ? dec.status == r::EvaluationStatus::REJECTED && !dec.withheld_client_order_id
                  : dec.status == r::EvaluationStatus::APPROVED &&
                        dec.withheld_client_order_id ==
                            std::optional<d::OrderId>{d::OrderId{next_withheld}});
        if (!code) {
            ++next_withheld;
        }
    }
    check(each_matches, "full day: each decision matches the oracle; withheld IDs consecutive");

    check_zero_sends(s, "full day");

    // The journal.
    const auto records = records_of(s.journal);
    check(records.size() == s.journal.head().record_count, "full day: journal holds every record");
    check(records_of_type(records, AT::MARKET_EVENT) == day.size(),
          "full day: one MARKET_EVENT record per event");
    check(records_of_type(records, AT::RISK_EVALUATION_INPUT) == proposals &&
              records_of_type(records, AT::RISK_DECISION) == proposals,
          "full day: one input and one decision record per evaluation");
    check(records_of_type(records, AT::CONFIG_LIFECYCLE) == 2,
          "full day: CONFIG_LIFECYCLE VALIDATION and ACTIVATION");
    check(records_of_type(records, AT::RECONCILIATION_RESULT) == 1,
          "full day: one RECONCILIATION_RESULT");
    check(records_of_type(records, AT::ALERT) == 0 &&
              records_of_type(records, AT::OPERATOR_ACTION) == 0,
          "full day: no kill-switch record");
    check(records.size() == 2u + 5u + 1u + day.size() + 2u * proposals,
          "full day: record count = config + transitions + reconciliation + events + evaluations");
    check(summary.records_written + proposals == records.size(),
          "full day: the runner wrote every record except RMS's decisions");

    // Every input is followed by its decision.
    bool paired = true;
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (records[i].type == AT::RISK_EVALUATION_INPUT) {
            paired = paired && i + 1 < records.size() && records[i + 1].type == AT::RISK_DECISION &&
                     records[i + 1].producer == rms_producer &&
                     records[i].producer == runner_producer;
        }
    }
    check(paired, "full day: each RISK_EVALUATION_INPUT is immediately followed by its decision");

    // The start-up path, decoded from the journal.
    std::vector<d::TradingTransition> transitions;
    for (const a::JournalRecord& rec : records) {
        if (rec.type == AT::TRADING_STATE_TRANSITION) {
            const auto t = ks::decode_trading_transition(rec.payload);
            check(t.has_value(), "full day: transition record decodes");
            if (t) {
                transitions.push_back(*t);
            }
        }
    }
    const std::array<std::pair<G, G>, 5> path{{{G::BOOT, G::SELF_TEST},
                                               {G::SELF_TEST, G::DATA_WARMUP},
                                               {G::DATA_WARMUP, G::RECONCILING},
                                               {G::RECONCILING, G::RECONCILING},
                                               {G::RECONCILING, G::SHADOW}}};
    const std::array<d::TradingEvent, 5> events{
        d::TradingEvent::CONFIG_LOADED, d::TradingEvent::SELF_TESTS_PASSED,
        d::TradingEvent::WARMUP_COMPLETE, d::TradingEvent::RECONCILIATION_MATCH,
        d::TradingEvent::HUMAN_ENABLE};
    bool path_ok = transitions.size() == path.size();
    for (std::size_t i = 0; path_ok && i < path.size(); ++i) {
        path_ok = transitions[i].from == path[i].first && transitions[i].to == path[i].second &&
                  transitions[i].input.event == events[i] &&
                  transitions[i].outcome == d::TradingTransitionOutcome::APPLIED;
    }
    check(path_ok, "full day: BOOT -> SELF_TEST -> DATA_WARMUP -> RECONCILING (MATCH) -> SHADOW");
    check(path_ok &&
              transitions[4].input.operator_id == std::optional<d::OperatorId>{shadow_operator} &&
              transitions[4].input.requested_mode == std::optional<G>{G::SHADOW},
          "full day: HUMAN_ENABLE by the operator, requesting SHADOW");

    // Observability: typed and journal-ingested counts agree.
    const obs::Metrics& typed = s.runner->observability().metrics();
    check(typed.approvals == summary.approvals && typed.rejections == summary.rejections,
          "full day: collector counted every decision");
    check(typed.current_trading_state == std::optional<G>{G::SHADOW},
          "full day: collector shows SHADOW");
    check(typed.market_states == summary.market_states, "full day: collector counted every state");
    check(typed.reconciliations_by_status[0] == 1, "full day: collector counted the MATCH");
    obs::ObservabilityCollector from_journal{
        *obs::ObservabilityConfig::create(d::Duration{30 * second}, d::Duration{90 * second})};
    check(!from_journal.ingest_all(s.journal, s.clock.peek()).has_value(),
          "full day: journal ingested by a second collector");
    const obs::Metrics& ingested = from_journal.metrics();
    check(ingested.journal_records == records.size() && ingested.journal_sequence_anomalies == 0,
          "full day: second collector saw every record in sequence");
    check(ingested.approvals == summary.approvals && ingested.rejections == summary.rejections,
          "full day: journal-decoded decisions agree with the runner");
    check(ingested.rejections_by_primary_code == typed.rejections_by_primary_code,
          "full day: journal-decoded rejection codes agree");
    check(s.alerts.alerts().size() > 0 && s.secondary.records.empty(),
          "full day: alerts reported (state changes); no emergency record");

    // The report.
    const std::string& report = run.report;
    check(contains(report, "trading_state SHADOW\n") && contains(report, "submits 0\n") &&
              contains(report, "cancels 0\n") && contains(report, "kill_switch_active 0\n"),
          "report: state, zero sends, latch");
    check(contains(report, "approvals " + std::to_string(summary.approvals) + "\n") &&
              contains(report, "requests_withheld " + std::to_string(summary.approvals) + "\n"),
          "report: approvals and withheld requests");
    check(count_of(report, "\ndecision intent=") == proposals, "report: one line per decision");
    check(count_of(report, "status=APPROVED") == summary.approvals &&
              count_of(report, "status=REJECTED") == summary.rejections,
          "report: decision statuses");
    check(contains(report, "rejections_by_primary_code{code=\"RMS_PRICE_BAND\"} " +
                               std::to_string(expected_by_code[static_cast<std::size_t>(
                                   std::find(d::all_rejection_codes.begin(),
                                             d::all_rejection_codes.end(), Code::RMS_PRICE_BAND) -
                                   d::all_rejection_codes.begin())]) +
                               "\n"),
          "report: rejections by primary code");
    check(contains(report, "# observability\n") && contains(report, "tp_"),
          "report: observability snapshot appended");

    check_replay_matches(s, "full day");

    // Negative controls: replay detects a changed input and a different config.
    const auto replay_records = records_of(s.journal);
    std::vector<a::JournalEntry> entries;
    for (const a::JournalRecord& rec : replay_records) {
        entries.push_back(a::JournalEntry{rec.timestamp, rec.producer, rec.type, rec.payload});
    }
    auto first_input = std::find_if(entries.begin(), entries.end(), [](const a::JournalEntry& e) {
        return e.type == AT::RISK_EVALUATION_INPUT;
    });
    check(first_input != entries.end() && first_input->payload.size() > 66,
          "negative control: an input record exists");
    if (first_input != entries.end() && first_input->payload.size() > 66) {
        first_input->payload[59] = static_cast<std::uint8_t>(first_input->payload[59] + 1u);
        Bytes sealed;
        a::JournalHead head = a::JournalHead::genesis();
        for (const a::JournalEntry& entry : entries) {
            auto encoded = a::encode_next_record(head, entry);
            if (!encoded.has_value()) {
                break;
            }
            sealed.insert(sealed.end(), encoded.value().bytes.begin(), encoded.value().bytes.end());
            head = encoded.value().head_after;
        }
        const BytesReader reader{std::move(sealed)};
        const auto tampered = replay(reader, head, config_text());
        check(!tampered.has_value() &&
                  tampered.failure().error == rp::ReplayError::DECISION_MISMATCH,
              "negative control: a changed quantity in an input is DECISION_MISMATCH");
    }
    const auto other_text = replay(s.journal, s.journal.head(), config_text() + "# changed\n");
    check(!other_text.has_value() && other_text.failure().error == rp::ReplayError::CONFIG_MISMATCH,
          "negative control: different config text is CONFIG_MISMATCH");
    const auto short_head = replay(
        s.journal, a::JournalHead{s.journal.head().record_count - 1, s.journal.head().last_hash},
        config_text());
    check(!short_head.has_value() && short_head.failure().error == rp::ReplayError::JOURNAL_INVALID,
          "negative control: a wrong head is JOURNAL_INVALID");

    // Determinism: a second run gives the same journal bytes and report.
    DayRun again = run_full_day();
    check(again.session->journal.bytes() == s.journal.bytes(),
          "determinism: identical journal bytes on a second run");
    check(again.session->journal.head() == s.journal.head(), "determinism: identical head");
    check(again.report == run.report, "determinism: identical report text");
}

// Rejected after the halt: RMS_TRADING_DISABLED first, RMS_KILL_SWITCH recorded.
void check_rejected_after_halt(const Session& s, std::size_t decisions_before,
                               std::string_view label)
{
    const std::string l{label};
    const auto& decisions = s.runner->decisions();
    check(decisions.size() > decisions_before, l + ": intents still evaluated after the halt");
    bool all = decisions.size() > decisions_before;
    for (std::size_t i = decisions_before; i < decisions.size(); ++i) {
        const sh::ShadowDecision& dec = decisions[i];
        const bool has_kill = std::find(dec.secondary_codes.begin(), dec.secondary_codes.end(),
                                        Code::RMS_KILL_SWITCH) != dec.secondary_codes.end();
        all = all && dec.trading_state == G::HALTED &&
              dec.status == r::EvaluationStatus::REJECTED &&
              dec.primary_code == std::optional<Code>{Code::RMS_TRADING_DISABLED} && has_kill &&
              !dec.withheld_client_order_id;
    }
    check(all, l + ": every later intent rejected (RMS_TRADING_DISABLED, RMS_KILL_SWITCH)");
}

void check_halted_by(const Session& s, Cause cause, std::string_view label)
{
    const std::string l{label};
    check(s.runner->trading_state() == G::HALTED, l + ": HALTED");
    check(s.runner->kill_switch_active(), l + ": kill switch latched");
    const obs::Metrics& m = s.runner->observability().metrics();
    check(m.fail_closed_triggers_by_cause[static_cast<std::size_t>(cause)] == 1,
          l + ": one fail-closed trigger with the expected cause");
    const auto halted = std::count_if(
        s.alerts.alerts().begin(), s.alerts.alerts().end(),
        [](const obs::Alert& alert) { return alert.kind == obs::AlertKind::TRADING_HALTED; });
    check(halted == 1, l + ": one TRADING_HALTED alert");
}

void test_fault_staleness()
{
    auto s = make_session();
    bring_to_shadow(*s, "staleness");
    check(feed_slots(*s, 100) == 0, "staleness: slots 1-100 accepted");
    const std::size_t before = s->runner->decisions().size();
    const std::uint64_t approvals = s->runner->summary().approvals;
    // The feed goes quiet for five minutes (slots 101-105 are lost).
    s->clock.set_time(d::Timestamp{session_open + 106 * slot_ns - millisecond});
    check(s->runner->heartbeat() == std::optional<SE>{SE::FAIL_CLOSED},
          "staleness: heartbeat fails closed on stale data");
    check_halted_by(*s, Cause::MARKET_DATA_INVALID, "staleness");
    const auto stale_alerts = std::count_if(
        s->alerts.alerts().begin(), s->alerts.alerts().end(), [](const obs::Alert& alert) {
            return alert.kind == obs::AlertKind::MARKET_DATA_STALE_ERROR;
        });
    check(stale_alerts > 0, "staleness: stale-data error alert raised");
    s->next_event = 106 * events_per_slot;
    feed_slots(*s, 150);
    check(s->runner->trading_state() == G::HALTED, "staleness: stays HALTED");
    check(s->runner->summary().approvals == approvals, "staleness: no approval after the halt");
    check_rejected_after_halt(*s, before, "staleness");
    check_zero_sends(*s, "staleness");
    check_replay_matches(*s, "staleness");
    check(s->runner->human_enable(shadow_operator) == std::optional<SE>{SE::WRONG_STATE},
          "staleness: no enable from HALTED");
}

void test_fault_operator_kill()
{
    auto s = make_session();
    bring_to_shadow(*s, "operator kill");
    check(feed_slots(*s, 50) == 0, "operator kill: slots 1-50 accepted");
    const std::size_t before = s->runner->decisions().size();
    check(!s->runner->operator_kill(d::OperatorId{7'002}, "rehearsal drill").has_value(),
          "operator kill: accepted");
    check_halted_by(*s, Cause::KILL_SWITCH, "operator kill");
    const auto records = records_of(s->journal);
    check(records_of_type(records, AT::OPERATOR_ACTION) == 1 &&
              records_of_type(records, AT::ALERT) == 1,
          "operator kill: activation and cancel summary journaled");
    feed_slots(*s, 80);
    check_rejected_after_halt(*s, before, "operator kill");
    check_zero_sends(*s, "operator kill");
    check_replay_matches(*s, "operator kill");
}

void test_fault_journal_failure()
{
    auto s = make_session();
    bring_to_shadow(*s, "journal failure");
    check(feed_slots(*s, 20) == 0, "journal failure: slots 1-20 accepted");
    s->journal.fail_next_append(a::MemoryFault::WRITE_FAILED);
    const auto& day = the_day();
    check(feed(*s, day[s->next_event++]) == std::optional<SE>{SE::JOURNAL_FAILED},
          "journal failure: the event fails with JOURNAL_FAILED");
    check_halted_by(*s, Cause::JOURNAL_WRITE_FAILURE, "journal failure");
    check(!s->secondary.records.empty(), "journal failure: records went to the secondary sink");
    check(s->runner->observability().metrics().emergency_records == s->secondary.records.size(),
          "journal failure: emergency records observed");
    check(s->runner->summary().journal_failures > 0, "journal failure: counted");
    const std::size_t decisions = s->runner->decisions().size();
    for (int i = 0; i < 20; ++i) {
        check(feed(*s, day[s->next_event++]) == std::optional<SE>{SE::JOURNAL_FAILED},
              "journal failure: later events fail closed");
    }
    check(s->runner->decisions().size() == decisions, "journal failure: nothing evaluated after");
    check(s->runner->trading_state() == G::HALTED, "journal failure: stays HALTED");
    check(s->runner->submits() == 0 && s->runner->cancels() == 0, "journal failure: zero sends");
}

void test_fault_clock_jump()
{
    auto s = make_session();
    bring_to_shadow(*s, "clock jump");
    check(feed_slots(*s, 3) == 0, "clock jump: slots 1-3 accepted");
    s->clock.set_time(d::Timestamp{s->clock.peek().nanoseconds_since_epoch() - second});
    check(s->runner->heartbeat() == std::optional<SE>{SE::FAIL_CLOSED},
          "clock jump: backward step fails closed");
    check_halted_by(*s, Cause::TIME_UNRELIABLE, "clock jump");
    check(s->runner->submits() == 0 && s->runner->cancels() == 0, "clock jump: zero sends");
}

void test_fault_market_source()
{
    auto s = make_session();
    bring_to_shadow(*s, "feed failure");
    check(feed_slots(*s, 5) == 0, "feed failure: slots 1-5 accepted");
    s->port->failing = true;
    const auto& day = the_day();
    check(feed(*s, day[s->next_event++]) == std::optional<SE>{SE::FAIL_CLOSED},
          "feed failure: a latching source error fails closed");
    check_halted_by(*s, Cause::MARKET_DATA_INVALID, "feed failure");
    check(s->runner->summary().market_events_refused == 1, "feed failure: refusal counted");
    check(feed(*s, day[s->next_event++]) == std::optional<SE>{SE::FAIL_CLOSED},
          "feed failure: later events still fail closed");
    check_zero_sends(*s, "feed failure");
    check_replay_matches(*s, "feed failure");
}

void test_market_event_refused_and_encoding()
{
    auto s = make_session();
    bring_to_shadow(*s, "refused");
    const auto& day = the_day();
    const d::MarketEvent& repeat = day[events_per_slot - 1];  // Slot 0 again: sequence regression.
    check(s->runner->on_market_event(repeat) == std::optional<SE>{SE::MARKET_DATA_REFUSED},
          "refused: a repeated feed sequence is refused");
    check(s->runner->summary().market_events_refused == 1, "refused: counted");
    check(s->runner->trading_state() == G::SHADOW, "refused: a non-latching refusal does not halt");
    const auto records = records_of(s->journal);
    check(!records.empty() && records.back().type == AT::MARKET_EVENT &&
              records.back().payload.size() == sh::market_event_payload_bytes &&
              records.back().payload.back() ==
                  1u + static_cast<unsigned>(md::MarketDataError::SEQUENCE_REGRESSION),
          "refused: journaled with its outcome");

    // Encoding layout.
    const d::MarketEvent& e = day[2];
    const auto payload = sh::encode_market_event_record(e, std::nullopt);
    check(payload.has_value() && payload->size() == sh::market_event_payload_bytes,
          "encoding: 83 bytes");
    if (payload && payload->size() == sh::market_event_payload_bytes) {
        const auto u64_at = [&](std::size_t off) {
            std::uint64_t v = 0;
            for (std::size_t i = 0; i < 8; ++i) {
                v |= static_cast<std::uint64_t>((*payload)[off + i]) << (8 * i);
            }
            return v;
        };
        check((*payload)[0] == sh::market_event_format_version, "encoding: version");
        check(u64_at(1) == e.header().id().value() && u64_at(9) == e.header().producer().value() &&
                  u64_at(17) == e.header().sequence().value(),
              "encoding: header");
        check(e.type() == d::MarketEventType::TRADE && u64_at(33) == e.instrument().value() &&
                  (*payload)[41] == static_cast<std::uint8_t>(d::MarketEventType::TRADE),
              "encoding: instrument and type (TRADE)");
        check(static_cast<std::int64_t>(u64_at(42)) == e.price().units() &&
                  static_cast<std::int64_t>(u64_at(50)) == e.size().value(),
              "encoding: price and size");
        check(static_cast<std::int64_t>(u64_at(66)) == e.receive_time().nanoseconds_since_epoch() &&
                  u64_at(74) == e.feed_sequence().value() && (*payload)[82] == 0u,
              "encoding: receive time, feed sequence, applied outcome");
    }
}

void test_no_margin_source()
{
    sh::ShadowConfig config = shadow_config();
    config.margin = std::nullopt;
    auto s = make_session(std::move(config));
    bring_to_shadow(*s, "no margin");
    feed_slots(*s, 10);
    const auto& decisions = s->runner->decisions();
    bool all = !decisions.empty();
    for (const sh::ShadowDecision& dec : decisions) {
        const bool has_margin = dec.primary_code == std::optional<Code>{Code::RMS_MARGIN} ||
                                std::find(dec.secondary_codes.begin(), dec.secondary_codes.end(),
                                          Code::RMS_MARGIN) != dec.secondary_codes.end();
        all = all && dec.status == r::EvaluationStatus::REJECTED && has_margin;
    }
    check(all, "no margin: every intent rejected with RMS_MARGIN (fail closed)");
    check(s->runner->summary().approvals == 0, "no margin: no approval");
}

void test_lifecycle_guards()
{
    {
        auto s = make_session();
        const auto& day = the_day();
        check(s->runner->on_market_event(day[0]) == std::optional<SE>{SE::NOT_STARTED},
              "guards: event before start");
        check(s->runner->heartbeat() == std::optional<SE>{SE::NOT_STARTED},
              "guards: heartbeat before start");
        check(s->runner->human_enable(shadow_operator) == std::optional<SE>{SE::NOT_STARTED},
              "guards: enable before start");
        check(s->runner->report().has_value(), "guards: report before start");
        check(!s->runner->start().has_value(), "guards: start");
        check(s->runner->start() == std::optional<SE>{SE::ALREADY_STARTED}, "guards: start twice");
        check(s->runner->reconcile(venue_view(*s)) == std::optional<SE>{SE::WRONG_STATE},
              "guards: reconcile during warm-up");
        check(s->runner->human_enable(shadow_operator) == std::optional<SE>{SE::WRONG_STATE},
              "guards: enable during warm-up");
        check(s->runner->trading_state() == G::DATA_WARMUP, "guards: refused calls change nothing");
        feed_slots(*s, 0);
        check(s->runner->trading_state() == G::RECONCILING, "guards: warm-up done");
        check(s->runner->human_enable(shadow_operator) == std::optional<SE>{SE::WRONG_STATE},
              "guards: enable before MATCH");
        check(s->runner->human_enable(d::OperatorId{0}) == std::optional<SE>{SE::INVALID_OPERATOR},
              "guards: zero operator");
        check(s->runner->trading_state() == G::RECONCILING, "guards: still RECONCILING");
        // Market data keeps flowing while reconciling; no intent is proposed.
        check(feed_slots(*s, 2) == 0, "guards: events accepted while RECONCILING");
        check(s->strategy.calls() == 0 && s->runner->decisions().empty() &&
                  s->runner->summary().evaluations == 0,
              "guards: no intent proposed or evaluated while RECONCILING");
        check(s->runner->trading_state() == G::RECONCILING, "guards: reconciling unchanged");
    }
    {
        // A venue order the platform does not know: MISMATCH -> HALTED.
        auto s = make_session();
        check(!s->runner->start().has_value(), "mismatch: start");
        feed_slots(*s, 0);
        rc::StateView venue = venue_view(*s);
        venue.orders.push_back(rc::OrderRecord{d::OrderId{1}, d::InstrumentId{101}, d::Side::BUY,
                                               d::Quantity{5}, d::OrderState::ACKNOWLEDGED,
                                               d::Quantity{0}});
        check(s->runner->reconcile(venue) == std::optional<SE>{SE::FAIL_CLOSED},
              "mismatch: reconcile fails closed");
        check(s->runner->trading_state() == G::HALTED, "mismatch: HALTED");
        check(s->runner->human_enable(shadow_operator) == std::optional<SE>{SE::WRONG_STATE},
              "mismatch: no enable");
        check(s->runner->observability().metrics().reconciliations_by_status[1] == 1,
              "mismatch: observed");
        check_zero_sends(*s, "mismatch");
    }
    {
        auto s = make_session();
        check(!s->runner->start().has_value(), "unavailable: start");
        feed_slots(*s, 0);
        check(s->runner->reconcile(std::nullopt) == std::optional<SE>{SE::FAIL_CLOSED},
              "unavailable: no venue view fails closed");
        check(s->runner->trading_state() == G::HALTED, "unavailable: HALTED");
    }
}

void test_startup_failures()
{
    {
        sh::ShadowConfig config = shadow_config();
        config.identity.config = config.identity.runner;  // Producers must differ.
        auto s = make_session(std::move(config));
        check(s->runner->start() == std::optional<SE>{SE::INVALID_CONFIG},
              "startup: duplicate producers refused");
        check(s->runner->trading_state() == G::DISABLED, "startup: invalid config -> DISABLED");
        check(s->journal.head().record_count == 1, "startup: only the BOOT_FAILED transition");
    }
    {
        sh::ShadowConfig config = shadow_config();
        config.instruments.push_back(config.instruments.front());
        auto s = make_session(std::move(config));
        check(s->runner->start() == std::optional<SE>{SE::INVALID_CONFIG},
              "startup: duplicate instrument refused");
    }
    {
        // A PAPER config: valid, but this runner reaches SHADOW only.
        auto s = make_session(shadow_config(State::PAPER));
        check(s->runner->start() == std::optional<SE>{SE::CONFIG_REJECTED},
              "startup: PAPER config refused");
        check(s->runner->trading_state() == G::DISABLED, "startup: PAPER config -> DISABLED");
    }
    {
        sh::ShadowConfig config = shadow_config();
        config.approval = approval(State::SHADOW, "author-a");  // Approver equals author.
        auto s = make_session(std::move(config));
        check(s->runner->start() == std::optional<SE>{SE::CONFIG_REJECTED},
              "startup: self-approved config refused");
        check(s->runner->trading_state() == G::DISABLED, "startup: self-approval -> DISABLED");
        const auto records = records_of(s->journal);
        check(records.size() == 2 && records[0].type == AT::CONFIG_LIFECYCLE,
              "startup: the rejected VALIDATION record and the transition are journaled");
        if (!records.empty()) {
            const auto lifecycle = a::decode_config_lifecycle(records[0].payload);
            check(lifecycle.has_value() &&
                      lifecycle.value().outcome == a::ConfigLifecycleOutcome::REJECTED,
                  "startup: VALIDATION REJECTED");
        }
    }
    {
        auto s = make_session();
        s->journal.fail_next_append(a::MemoryFault::WRITE_FAILED);
        check(s->runner->start() == std::optional<SE>{SE::JOURNAL_FAILED},
              "startup: journal failure refused");
        check(s->runner->trading_state() == G::DISABLED, "startup: journal failure -> DISABLED");
        const auto records = s->runner->summary().records_written;
        check(records == 0, "startup: nothing written to a halted journal");
    }
    {
        sh::ShadowConfig config = shadow_config();
        config.stale_halt_age = d::Duration{0};
        auto s = make_session(std::move(config));
        check(s->runner->start() == std::optional<SE>{SE::INVALID_CONFIG},
              "startup: zero staleness limit refused");
    }
}

void test_port()
{
    sh::ShadowExecutionPort port;
    check(port.request_cancel(d::OrderId{1}) ==
              std::optional<ex::ExecutionError>{ex::ExecutionError::VENUE_UNREACHABLE},
          "port: cancel refused");
    const ex::EventBatch batch = port.advance_to(d::Timestamp{1});
    check(batch.has_value() && batch.events().empty(), "port: no events, ever");
    check(port.submits() == 0 && port.cancels() == 1 && port.advances() == 1,
          "port: every call counted");
}

// ---------------------------------------------------------------------------
// Source scan
// ---------------------------------------------------------------------------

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

constexpr std::string_view banned_tokens[] = {
    // Ambient time (the injected clock only).
    "<chrono>",
    "std::chrono",
    "system_clock",
    "steady_clock",
    "<ctime>",
    "std::time(",
    "::time(",
    "time(nullptr",
    "time(NULL",
    "SystemClock",
    "GetSystemTime",
    "QueryPerformance",
    // File, console, environment, and network I/O.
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
    "socket",
    "winsock",
    "<windows.h>",
    "http",
    "curl",
    // Randomness.
    "<random>",
    "rand(",
    // Threads (single-threaded).
    "<thread>",
    "<atomic>",
    "<mutex>",
    "<future>",
    "std::thread",
    "std::async",
    // Debug-only checks and escaping exceptions.
    "<cassert>",
    "assert(",
    "throw ",
    "throw;",
    // Process control.
    "std::exit",
    "std::abort",
    "terminate(",
};

// Anything that could send, wire a venue, or reach a mode other than SHADOW.
constexpr std::string_view send_tokens[] = {
    ".submit(",
    "->submit(",
    ".request_cancel(",
    "->request_cancel(",
    ".request_cancels(",
    "->request_cancels(",
    "register_working_order",
    "ExecutionPort&",
    "ExecutionPort*",
    "ExecutionRequestIssuer",
    "ExecutionIssuanceKey",
    "adapters::",
    "OperatorConsole",
    "OperatorAuthority",
    "GlobalTradingState::PAPER",
    "LIMITED_LIVE",
    "GlobalTradingState::LIVE",
    "OPERATOR_MODE_CHANGE",
    "const_cast",
};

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

std::vector<std::filesystem::path> sources_under(const std::filesystem::path& dir)
{
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        const auto ext = it->path().extension();
        if (it->is_regular_file() && (ext == ".hpp" || ext == ".cpp")) {
            files.push_back(it->path());
        }
    }
    check(!ec, "directory scanned without error: " + dir.string());
    return files;
}

void scan_shadow_file(const std::filesystem::path& file)
{
    const std::string text = read_text(file);
    const std::string code = strip_comments(text);
    for (const std::string& token : tokens_in(code, banned_tokens)) {
        check(false, "banned token '" + token + "' in " + file.string());
    }
    for (const std::string& token : tokens_in(code, send_tokens)) {
        check(false, "send-path token '" + token + "' in " + file.string());
    }
    // Includes: the standard library and the components the runner wires;
    // no adapter, no replay, no strategy.
    static constexpr std::string_view allowed_prefixes[] = {
        "#include <trading_platform/audit/journal.hpp>",
        "#include <trading_platform/domain/",
        "#include <trading_platform/execution/execution_port.hpp>",
        "#include <trading_platform/kill_switch/kill_switch.hpp>",
        "#include <trading_platform/market_data/market_data_port.hpp>",
        "#include <trading_platform/observability/observability.hpp>",
        "#include <trading_platform/reconciliation/reconciliation_engine.hpp>",
        "#include <trading_platform/rms/config_loader.hpp>",
        "#include <trading_platform/rms/risk_engine.hpp>",
        "#include <trading_platform/shadow/shadow_runner.hpp>",
    };
    std::istringstream lines{text};
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("#include <trading_platform/", 0) == 0) {
            bool allowed = false;
            for (const std::string_view prefix : allowed_prefixes) {
                allowed = allowed || line.rfind(prefix, 0) == 0;
            }
            check(allowed, "allowed include in " + file.string() + ": " + line);
        } else if (line.rfind("#include \"", 0) == 0) {
            check(false, "no quoted include in " + file.string() + ": " + line);
        }
    }
}

// Every function declared in the header is noexcept: each statement that
// declares a function (ends in `;` and has a parameter list) has `noexcept`,
// except deleted and defaulted special members and constants.
void scan_noexcept(const std::filesystem::path& header)
{
    const std::string code = strip_comments(read_text(header));
    std::size_t declarations = 0;
    std::string statement;
    for (const char ch : code) {
        if (ch == '\n') {
            statement.push_back(' ');
            continue;
        }
        statement.push_back(ch);
        if (ch != ';' && ch != '{' && ch != '}') {
            continue;
        }
        const bool is_function = ch == ';' && statement.find('(') != std::string::npos &&
                                 statement.find("= delete") == std::string::npos &&
                                 statement.find("= default") == std::string::npos &&
                                 statement.find("return") == std::string::npos &&
                                 statement.find("inline constexpr") == std::string::npos &&
                                 statement.find("static_assert") == std::string::npos &&
                                 statement.find("friend") == std::string::npos;
        if (is_function) {
            ++declarations;
            check(statement.find("noexcept") != std::string::npos,
                  "noexcept declaration: " + statement);
        }
        statement.clear();
    }
    check(declarations >= 20,
          "noexcept scan saw the runner declarations (" + std::to_string(declarations) + ")");
}

void test_source_scan(const std::filesystem::path& root)
{
    std::vector<std::filesystem::path> files;
    for (const auto& dir :
         {root / "include" / "trading_platform" / "shadow", root / "src" / "shadow_runner"}) {
        std::error_code ec;
        check(std::filesystem::is_directory(dir, ec), "directory exists: " + dir.string());
        for (const auto& f : sources_under(dir)) {
            files.push_back(f);
        }
    }
    check(files.size() == 2, "shadow header and source scanned");
    for (const auto& file : files) {
        scan_shadow_file(file);
    }
    scan_noexcept(root / "include" / "trading_platform" / "shadow" / "shadow_runner.hpp");

    // Nothing else in production includes the runner (only tests use it).
    std::size_t scanned = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        for (const auto& file : sources_under(dir)) {
            const auto parent = file.parent_path().filename();
            if (parent == "shadow" || parent == "shadow_runner") {
                continue;
            }
            ++scanned;
            check(!contains(read_text(file), "trading_platform/shadow/"),
                  "no shadow include in " + file.string());
        }
    }
    check(scanned > 20, "production sources scanned for shadow includes");

    // Positive controls.
    check(strip_comments("int x; // std::chrono\n/* <thread> */ int y;") == "int x; \n int y;",
          "comment stripping (positive control)");
    check(
        !tokens_in("auto t = std::chrono::system_clock::now(); assert(t);", banned_tokens).empty(),
        "scan detects time and asserts (positive control)");
    check(!tokens_in("port.submit(request); p->request_cancel(id);", send_tokens).empty(),
          "scan detects send calls (positive control)");
    check(!tokens_in(strip_comments(read_text(root / "src" / "kill_switch" / "kill_switch.cpp")),
                     send_tokens)
               .empty(),
          "scan detects the kill switch's cancel call (positive control)");
    check(!tokens_in(strip_comments(
                         read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp")),
                     banned_tokens)
               .empty(),
          "scan detects file I/O in the file adapter (positive control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: shadow_rehearsal_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_recording_shape();
    test_full_day();
    test_fault_staleness();
    test_fault_operator_kill();
    test_fault_journal_failure();
    test_fault_clock_jump();
    test_fault_market_source();
    test_market_event_refused_and_encoding();
    test_no_margin_source();
    test_lifecycle_guards();
    test_startup_failures();
    test_port();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("shadow_rehearsal_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
