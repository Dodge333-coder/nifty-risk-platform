// Unit and property tests for the deterministic replay engine (TPLAT-022):
// the RISK_DECISION v1/v2, RISK_EVALUATION_INPUT, and CONFIG_LIFECYCLE
// payload codecs; bit-for-bit replay of RMS decisions with a digest compare;
// tamper, head (trust anchor), and config checks; clock stepping; RMS state
// reconstruction; a table of negative controls; and source scans.
// Self-contained and offline; no external test framework.
//
// Usage: replay_test <repository root>
// The repository root is used only to scan the replay sources. Every journal
// is built in memory by running the real RiskEngine over synthetic inputs (no
// committed fixtures); the test writes no files. Checks are runtime code and
// are unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/memory_journal.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/replay/replay_engine.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/rms/risk_config.hpp>
#include <trading_platform/rms/risk_engine.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace a = trading_platform::audit;
namespace d = trading_platform::domain;
namespace r = trading_platform::rms;
namespace rp = trading_platform::replay;

namespace {

using Bytes = std::vector<std::uint8_t>;
using Code = d::RejectionCode;
using State = d::ReachableTradingState;
using RError = rp::ReplayError;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Journaled and reported numeric values never move.
static_assert(static_cast<int>(d::AuditEventType::RISK_EVALUATION_INPUT) == 15);
static_assert(a::is_defined(d::AuditEventType::RISK_EVALUATION_INPUT));
static_assert(static_cast<int>(d::AuditEventType::BLOCKED_BY_KILL_SWITCH) == 16);
static_assert(a::is_defined(d::AuditEventType::BLOCKED_BY_KILL_SWITCH));
static_assert(static_cast<int>(d::AuditEventType::CLOCK_REGRESSION) == 18);
static_assert(!a::is_defined(static_cast<d::AuditEventType>(19)));
static_assert(a::risk_decision_format_version == 2);
static_assert(a::risk_evaluation_input_format_version == 2);
static_assert(a::config_lifecycle_format_version == 1);
static_assert(static_cast<int>(RError::INVALID_BUILD_IDENTITY) == 0);
static_assert(static_cast<int>(RError::JOURNAL_INVALID) == 3);
static_assert(static_cast<int>(RError::DECISION_MISMATCH) == 13);
static_assert(static_cast<int>(RError::RESOURCE_EXHAUSTED) == 16);
static_assert(rp::to_string(RError::DIGEST_MISMATCH) == "DIGEST_MISMATCH");
static_assert(
    noexcept(std::declval<rp::ReplayEngine&>().run(std::declval<const rp::ReplayRequest&>())));
static_assert(noexcept(a::decode_risk_decision(std::span<const std::uint8_t>{})));
static_assert(noexcept(a::decode_risk_evaluation_input(std::span<const std::uint8_t>{})));
static_assert(noexcept(a::decode_config_lifecycle(std::span<const std::uint8_t>{})));

constexpr bool replay_errors_named()
{
    for (int v = 0; v <= 16; ++v) {
        if (rp::to_string(static_cast<RError>(v)) == "INVALID") {
            return false;
        }
    }
    return rp::to_string(static_cast<RError>(17)) == "INVALID";
}
static_assert(replay_errors_named());

// ---------------------------------------------------------------------------
// Minimal test harness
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

std::string describe(const rp::ReplayResult& result)
{
    if (result.has_value()) {
        return "OK";
    }
    const rp::ReplayFailure& f = result.failure();
    std::string s{rp::to_string(f.error)};
    s += " at record " + std::to_string(f.record_number);
    if (f.journal_failure) {
        s += " (journal " + std::string{a::to_string(f.journal_failure->error)} + ")";
    }
    if (f.config_failure) {
        s += " (config " + std::string{r::to_string(f.config_failure->error)} + ")";
    }
    return s;
}

// Checks that `result` failed with `error` (and, if given, at `record`).
void expect_failure(const rp::ReplayResult& result, RError error, std::string_view what,
                    std::optional<std::uint64_t> record = std::nullopt)
{
    const bool ok = !result.has_value() && result.failure().error == error &&
                    (!record || result.failure().record_number == *record);
    std::string text{what};
    text += ": expected ";
    text += rp::to_string(error);
    if (record) {
        text += " at record " + std::to_string(*record);
    }
    text += ", got " + describe(result);
    check(ok, text);
}

// ---------------------------------------------------------------------------
// Test data (synthetic placeholders only; no real limits or accounts)
// ---------------------------------------------------------------------------

constexpr std::int64_t second = 1'000'000'000;
constexpr std::int64_t millisecond = 1'000'000;
// 1'700'000'000 s after the epoch is 2023-11-14T22:13:20Z.
constexpr std::int64_t base_time = 1'700'000'000 * second;
constexpr std::int64_t effective_time = base_time - 3'600 * second;  // 21:13:20Z
constexpr std::int64_t approval_time = base_time - 7'200 * second;   // 20:13:20Z

constexpr d::ProducerId config_producer{55};
constexpr d::ProducerId orchestration_producer{66};
constexpr d::ProducerId alert_producer{44};
constexpr d::ProducerId rms_producer{77};

d::Money money(std::string_view text) { return *d::Money::parse(text); }
d::Price px(std::string_view text) { return *d::Price::parse(text); }

// The config the text describes (the TPLAT-021 test config).
r::RiskConfig base_config()
{
    r::RiskConfig c;
    c.version = d::ConfigVersion::create("RISK-PAPER-7");
    c.schema_version = 1u;
    c.mode = State::PAPER;
    c.effective_from = d::Timestamp{effective_time};
    c.change_record_id = r::ChangeRecordId::create("CR-2026-0042");
    c.allowed_modes = std::vector<State>{State::PAPER};
    c.allowed_instruments =
        std::vector<d::InstrumentId>{d::InstrumentId{101}, d::InstrumentId{102}};
    c.allowed_strategies = std::vector<d::StrategyId>{d::StrategyId{5}, d::StrategyId{6}};
    c.allowed_order_types = std::vector<d::OrderType>{d::OrderType::LIMIT, d::OrderType::MARKET};
    c.max_market_data_age = d::Duration{1'500 * millisecond};
    c.max_price_deviation_bps = 250u;
    c.min_order_quantity = d::Quantity{1};
    c.max_order_quantity = d::Quantity{1'000};
    c.lot_size = d::Quantity{1};
    c.max_order_notional = money("50000.5");
    c.max_open_orders = 10u;
    c.max_orders_per_window = 3u;
    c.order_rate_window = d::Duration{1'000 * millisecond};
    c.max_position = d::Quantity{500};
    c.max_gross_exposure = money("200000");
    c.max_net_exposure = money("100000");
    c.max_daily_loss = money("10000");
    c.max_drawdown = money("20000");
    c.loss_breach_policy = r::LossBreachPolicy::REDUCE_ONLY;
    c.min_margin_buffer = money("100.25");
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

std::string
config_text(std::string_view comment = "Synthetic test config; placeholder values only.")
{
    std::string text = "# ";
    text += comment;
    text += "\n";
    const std::pair<std::string_view, std::string> fields[] = {
        {"schema_version", "1"},
        {"config_version", "RISK-PAPER-7"},
        {"checksum", hex(*base_config().checksum)},
        {"mode", "PAPER"},
        {"effective_from", "2023-11-14T21:13:20Z"},
        {"change_record_id", "CR-2026-0042"},
        {"allowed_modes", "[PAPER]"},
        {"allowed_instruments", "[101, 102]"},
        {"allowed_strategies", "[5, 6]"},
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

r::ConfigApprovalRecord base_approval(std::string_view approver = "approver-b")
{
    const r::RiskConfig c = base_config();
    return r::ConfigApprovalRecord{*c.version,      *c.checksum,   *c.change_record_id,
                                   who("author-a"), who(approver), d::Timestamp{approval_time}};
}

rp::BuildIdentity build_identity()
{
    return rp::BuildIdentity{"0000000000000000000000000000000000000000", "MSVC synthetic test"};
}

// splitmix64: deterministic pseudo-random numbers for recorded-seed tests.
struct SplitMix {
    std::uint64_t state;
    std::uint64_t next()
    {
        state += 0x9E3779B97F4A7C15u;
        std::uint64_t z = state;
        z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9u;
        z = (z ^ (z >> 27u)) * 0x94D049BB133111EBu;
        return z ^ (z >> 31u);
    }
    std::uint64_t below(std::uint64_t n) { return next() % n; }
};

// ---------------------------------------------------------------------------
// The original run: the system that wrote the journal
// ---------------------------------------------------------------------------

// One evaluation by the original system.
struct Step {
    std::uint64_t intent = 1;
    State state = State::PAPER;
    std::int64_t advance_ms = 100;     // Clock step before the input record.
    std::int64_t decide_delay_ns = 0;  // Clock step between input and evaluation.
    d::Side side = d::Side::BUY;
    std::int64_t quantity = 10;
    bool market_order = false;
    std::string_view limit = "100";
    bool kill = false;
    std::uint64_t epoch = 1;  // Kill-switch latch epoch; 0 is invalid (TPLAT-052).
    std::uint8_t health = 0;  // rms::ExecutionHealth value.
    d::TimeHealth time = d::TimeHealth::RELIABLE;
    bool live_next = false;           // Live IDs include the engine's next client order ID.
    std::vector<std::uint64_t> live;  // Other live client order IDs.
    bool margin = true;
    int alerts_before = 0;
    std::int64_t market_age_ms = 0;
    std::uint32_t unresolved = 0;
    // Expected result when checked: nullopt means APPROVED.
    bool check_expected = false;
    std::optional<Code> expected;
};

Step approve(std::uint64_t intent)
{
    Step s;
    s.intent = intent;
    s.check_expected = true;
    return s;
}

Step reject(std::uint64_t intent, Code code)
{
    Step s = approve(intent);
    s.expected = code;
    return s;
}

const r::EngineIdentity first_identity{rms_producer, d::ContractId{1'000}, d::SequenceNumber{1},
                                       d::RiskDecisionId{5'000}, d::OrderId{9'000}};

struct Original {
    a::MemoryJournal journal;
    d::ManualClock clock{d::Timestamp{base_time}};
    std::optional<r::LoadedRiskConfig> loaded;
    std::optional<r::RiskEngine> engine;
    std::uint64_t next_header = 1'000'000;
    std::uint64_t next_client_order_id = first_identity.first_client_order_id.value();
    std::vector<a::RiskEvaluationInputRecord> inputs;
    std::vector<r::RiskEvaluationResult> results;
    std::vector<std::uint64_t> input_records;     // Sequence number of each input.
    std::vector<std::uint64_t> decision_records;  // Sequence number of each decision.
    std::uint64_t alerts = 0;
    std::uint64_t lifecycle_records = 0;
    bool ok = true;
};

void append(Original& o, const a::JournalResult<a::JournalEntry>& entry, std::string_view what)
{
    const bool ok = entry.has_value() && o.journal.append(entry.value()).has_value();
    o.ok = o.ok && ok;
    check(ok, std::string{"original run appends "} + std::string{what});
}

a::RiskEvaluationInputRecord make_input(Original& o, const Step& s)
{
    const d::Timestamp now = o.clock.peek();
    const auto header = [&]() {
        const std::uint64_t id = o.next_header++;
        return d::ContractHeader::create(d::ContractId{id}, orchestration_producer,
                                         d::SequenceNumber{id}, now)
            .value();
    };
    const auto terms = d::OrderTerms::create(
                           d::InstrumentId{101}, d::StrategyId{5}, s.side, d::Quantity{s.quantity},
                           s.market_order ? d::OrderType::MARKET : d::OrderType::LIMIT,
                           s.market_order ? std::nullopt : std::optional<d::Price>{px(s.limit)},
                           d::TimeInForce::DAY)
                           .value();
    const auto intent = d::OrderIntent::create(header(), d::IntentId{s.intent}, terms).value();
    const auto market =
        d::MarketState::create(header(), d::InstrumentId{101}, px("100"), now,
                               d::Duration{s.market_age_ms * millisecond}, {true, true, true})
            .value();
    const auto position =
        d::PositionSnapshot::create(header(), d::InstrumentId{101}, d::PositionSource::INTERNAL,
                                    d::Quantity{0}, 0u, money("0"), money("0"), now)
            .value();
    std::vector<d::OrderId> live;
    for (const std::uint64_t id : s.live) {
        live.push_back(d::OrderId{id});
    }
    if (s.live_next) {
        live.push_back(d::OrderId{o.next_client_order_id});
    }
    return a::RiskEvaluationInputRecord{
        s.state,
        intent,
        market,
        position,
        d::Quantity{0},
        d::Quantity{0},
        0u,
        s.unresolved,
        std::move(live),
        money("0"),
        money("0"),
        money("0"),
        money("0"),
        s.margin ? std::optional<a::MarginRecord>{a::MarginRecord{money("10000"), money("100")}}
                 : std::nullopt,
        s.kill,
        d::KillSwitchEpoch{s.epoch},
        s.health,
        s.time,
    };
}

// The identity an engine continuing after `o`'s evaluations must use: every
// counter one past the largest value used (computed from the results, not
// from the journal).
r::EngineIdentity continuing_identity(const Original& o)
{
    std::uint64_t contract = 0;
    std::uint64_t sequence = 0;
    std::uint64_t decision = 0;
    for (const auto& res : o.results) {
        if (res.decision) {
            contract = std::max(contract, res.decision->header().id().value());
            sequence = std::max(sequence, res.decision->header().sequence().value());
            decision = std::max(decision, res.decision->decision_id().value());
        }
        if (res.request) {
            contract = std::max(contract, res.request->header().id().value());
            sequence = std::max(sequence, res.request->header().sequence().value());
        }
    }
    return r::EngineIdentity{rms_producer, d::ContractId{contract + 1u},
                             d::SequenceNumber{sequence + 1u}, d::RiskDecisionId{decision + 1u},
                             d::OrderId{o.next_client_order_id}};
}

struct OriginalOptions {
    // The original engine is replaced by a fresh one (continuing counters,
    // losing seen intents and the rate window) before this step.
    std::optional<std::size_t> restart_before;
    std::string text = config_text();
    r::ConfigApprovalRecord approval = base_approval();
    r::EngineIdentity identity = first_identity;
};

std::unique_ptr<Original> run_original(const std::vector<Step>& steps,
                                       const OriginalOptions& options = OriginalOptions{})
{
    auto o = std::make_unique<Original>();
    const auto text_sha = r::config_text_sha256(options.text);
    const auto parsed = r::parse_risk_config(options.text, options.approval);
    const auto validation = r::config_lifecycle_record(a::ConfigLifecycleStage::VALIDATION,
                                                       *text_sha, options.approval, parsed);
    append(*o, a::config_lifecycle_entry(*validation, o->clock.now(), config_producer),
           "VALIDATION record");
    ++o->lifecycle_records;
    if (!parsed.has_value()) {
        o->ok = false;
        return o;
    }
    const auto activated = r::activate_risk_config(parsed.value(), o->clock.now());
    const auto activation = r::config_lifecycle_record(a::ConfigLifecycleStage::ACTIVATION,
                                                       *text_sha, options.approval, activated);
    append(*o, a::config_lifecycle_entry(*activation, o->clock.now(), config_producer),
           "ACTIVATION record");
    ++o->lifecycle_records;
    if (!activated.has_value()) {
        o->ok = false;
        return o;
    }
    o->loaded = activated.value();
    o->engine.emplace(o->journal, o->clock, o->loaded->config, o->loaded->record, options.identity);
    o->next_client_order_id = options.identity.first_client_order_id.value();

    for (std::size_t i = 0; i < steps.size(); ++i) {
        const Step& s = steps[i];
        if (options.restart_before == i) {
            const r::EngineIdentity next = continuing_identity(*o);
            o->engine.reset();
            o->engine.emplace(o->journal, o->clock, o->loaded->config, o->loaded->record, next);
        }
        o->ok = o->clock.advance(d::Duration{s.advance_ms * millisecond}) && o->ok;
        for (int k = 0; k < s.alerts_before; ++k) {
            append(*o,
                   a::JournalEntry{o->clock.now(), alert_producer, d::AuditEventType::ALERT,
                                   Bytes{0x41, static_cast<std::uint8_t>(k)}},
                   "ALERT record");
            ++o->alerts;
        }
        a::RiskEvaluationInputRecord input = make_input(*o, s);
        append(*o, a::risk_evaluation_input_entry(input, o->clock.now(), orchestration_producer),
               "RISK_EVALUATION_INPUT record");
        o->input_records.push_back(o->journal.head().record_count);
        o->ok = o->clock.advance(d::Duration{s.decide_delay_ns}) && o->ok;

        const r::RiskInputs inputs{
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
            input.margin ? std::optional<r::MarginView>{r::MarginView{input.margin->available,
                                                                      input.margin->required}}
                         : std::nullopt,
            input.kill_switch_active,
            *input.kill_switch_epoch,
            static_cast<r::ExecutionHealth>(input.execution_health),
            input.time_health,
        };
        r::RiskEvaluationResult result = o->engine->evaluate_order(inputs, input.trading_state);
        o->ok = result.journaled && o->ok;
        o->decision_records.push_back(o->journal.head().record_count);
        if (s.check_expected) {
            const bool as_expected = s.expected ? result.status == r::EvaluationStatus::REJECTED &&
                                                      result.decision &&
                                                      result.decision->primary_code() == s.expected
                                                : result.status == r::EvaluationStatus::APPROVED;
            check(as_expected, "original run step " + std::to_string(i + 1) + " (intent " +
                                   std::to_string(s.intent) + ") has the expected result");
        }
        if (result.status == r::EvaluationStatus::APPROVED) {
            ++o->next_client_order_id;
        }
        o->inputs.push_back(std::move(input));
        o->results.push_back(std::move(result));
    }
    return o;
}

// The main fixture: every step's result is checked in the original run, so
// the journal is known to contain approvals, the rate limit, duplicate
// intents far apart, a duplicate client order ID, and rejections from every
// stage, in PAPER, SHADOW, HALTED, and REPLAY.
std::vector<Step> main_steps()
{
    std::vector<Step> s;
    s.push_back(approve(1));  // Client order 9000.
    s.push_back(approve(2));  // 9001
    s.push_back(approve(3));  // 9002
    s.back().alerts_before = 1;
    s.push_back(reject(4, Code::RMS_ORDER_RATE));  // Fourth approval in the 1 s window.
    s.push_back(reject(2, Code::RMS_DUPLICATE_INTENT));
    s.push_back(approve(5));  // 9003; the window has moved on.
    s.back().advance_ms = 1'200;
    s.push_back(reject(6, Code::RMS_PRICE_BAND));
    s.back().limit = "200";
    s.push_back(reject(7, Code::RMS_KILL_SWITCH));
    s.back().kill = true;
    s.push_back(reject(8, Code::RMS_TRADING_DISABLED));
    s.back().state = State::HALTED;
    s.push_back(reject(9, Code::RMS_TRADING_DISABLED));  // RMS never approves in REPLAY.
    s.back().state = State::REPLAY;
    s.back().alerts_before = 2;
    s.push_back(reject(10, Code::RMS_DUPLICATE_ORDER));
    s.back().live_next = true;
    s.push_back(reject(11, Code::RMS_TIME_UNRELIABLE));
    s.back().time = d::TimeHealth::BACKWARD_JUMP;
    s.push_back(reject(12, Code::RMS_EXECUTION_DEGRADED));
    s.back().health = 1;
    s.push_back(reject(13, Code::RMS_INSTRUMENT_DENIED));  // SHADOW is not an allowed mode.
    s.back().state = State::SHADOW;
    s.push_back(approve(14));  // 9004; evaluated 1 ms after its input record.
    s.back().decide_delay_ns = millisecond;
    s.push_back(approve(15));  // 9005; market order, other live orders.
    s.back().market_order = true;
    s.back().live = {9'000, 9'001};
    s.push_back(reject(16, Code::RMS_MARGIN));
    s.back().margin = false;
    s.push_back(reject(1, Code::RMS_DUPLICATE_INTENT));  // Seventeen decisions later.
    s.back().advance_ms = 2'000;
    s.push_back(approve(17));  // 9006; sell.
    s.back().side = d::Side::SELL;
    s.push_back(reject(18, Code::RMS_RECONCILIATION_REQUIRED));
    s.back().unresolved = 1;
    s.push_back(reject(19, Code::RMS_KILL_SWITCH));  // Unknown latch epoch (TPLAT-052).
    s.back().epoch = 0;
    return s;
}

constexpr std::size_t rate_limit_step = 3;       // Step 4: RMS_ORDER_RATE.
constexpr std::size_t late_duplicate_step = 17;  // Step 18: intent 1 again.

// ---------------------------------------------------------------------------
// Replay helpers
// ---------------------------------------------------------------------------

// A reader over journal bytes (a copy that tests can tamper with).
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
    const auto t1 =
        host.apply(d::TradingInput::signal(d::TradingEvent::CONFIG_LOADED, d::Timestamp{0}));
    const auto t2 =
        host.apply(d::TradingInput::signal(d::TradingEvent::SELF_TESTS_PASSED, d::Timestamp{0}));
    check(t1.outcome == d::TradingTransitionOutcome::APPLIED &&
              t2.outcome == d::TradingTransitionOutcome::APPLIED &&
              host.reachable_state() == State::REPLAY,
          "host trading state machine reaches REPLAY");
    return host;
}

rp::ReplayResult replay(const a::JournalReader& reader, const a::JournalHead& head,
                        std::string_view text, d::ManualClock& clock,
                        const d::TradingStateMachine& host,
                        const rp::BuildIdentity& build = build_identity())
{
    rp::ReplayEngine engine{reader, clock, host};
    return engine.run(rp::ReplayRequest{head, text, build});
}

rp::ReplayResult replay(const a::JournalReader& reader, const a::JournalHead& head,
                        std::string_view text)
{
    d::ManualClock clock{d::Timestamp{0}};
    const d::TradingStateMachine host = replay_host();
    return replay(reader, head, text, clock, host);
}

std::vector<a::JournalRecord> records_of(const Original& o)
{
    auto records = o.journal.read_all();
    check(records.has_value(), "original journal verifies");
    return records.has_value() ? records.value() : std::vector<a::JournalRecord>{};
}

std::vector<a::JournalEntry> entries_of(const Original& o)
{
    std::vector<a::JournalEntry> entries;
    for (const a::JournalRecord& rec : records_of(o)) {
        entries.push_back(a::JournalEntry{rec.timestamp, rec.producer, rec.type, rec.payload});
    }
    return entries;
}

// A new, valid chain over `entries` (as an attacker who can rewrite the whole
// journal and the anchor would build it).
struct Resealed {
    Bytes bytes;
    a::JournalHead head;
};

Resealed reseal(const std::vector<a::JournalEntry>& entries)
{
    Resealed out{{}, a::JournalHead::genesis()};
    for (const a::JournalEntry& entry : entries) {
        auto encoded = a::encode_next_record(out.head, entry);
        check(encoded.has_value(), "reseal encodes the entry");
        if (!encoded.has_value()) {
            break;
        }
        out.bytes.insert(out.bytes.end(), encoded.value().bytes.begin(),
                         encoded.value().bytes.end());
        out.head = encoded.value().head_after;
    }
    return out;
}

rp::ReplayResult replay_entries(const std::vector<a::JournalEntry>& entries, std::string_view text)
{
    Resealed sealed = reseal(entries);
    const BytesReader reader{std::move(sealed.bytes)};
    return replay(reader, sealed.head, text);
}

rp::ReplayResult replay_entries(const std::vector<a::JournalEntry>& entries)
{
    return replay_entries(entries, config_text());
}

// SHA-256 over each RISK_DECISION payload preceded by its u32 little-endian
// length, computed here independently of the replay engine.
d::Sha256Digest decisions_digest(const std::vector<a::JournalRecord>& records)
{
    a::Sha256 hasher;
    for (const a::JournalRecord& rec : records) {
        if (rec.type != d::AuditEventType::RISK_DECISION) {
            continue;
        }
        const std::size_t n = rec.payload.size();
        const std::array<std::uint8_t, 4> length{static_cast<std::uint8_t>(n & 0xFFu),
                                                 static_cast<std::uint8_t>((n >> 8u) & 0xFFu),
                                                 static_cast<std::uint8_t>((n >> 16u) & 0xFFu),
                                                 static_cast<std::uint8_t>((n >> 24u) & 0xFFu)};
        hasher.update(std::span<const std::uint8_t>{length});
        hasher.update(std::span<const std::uint8_t>{rec.payload});
    }
    const auto digest = hasher.finish();
    return digest ? *digest : d::Sha256Digest::zero();
}

std::uint64_t approvals_of(const Original& o)
{
    return static_cast<std::uint64_t>(
        std::count_if(o.results.begin(), o.results.end(), [](const r::RiskEvaluationResult& res) {
            return res.status == r::EvaluationStatus::APPROVED;
        }));
}

template <typename T> std::optional<a::JournalError> error_of(const a::JournalResult<T>& result)
{
    if (result.has_value()) {
        return std::nullopt;
    }
    return result.failure().error;
}

// Number of proper prefixes of `good` that `decode` refuses as MALFORMED_RECORD.
template <typename Decode> std::size_t prefixes_refused(const Bytes& good, Decode decode)
{
    std::size_t refused = 0;
    for (std::size_t n = 0; n < good.size(); ++n) {
        const Bytes prefix(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(n));
        refused += error_of(decode(prefix)) == a::JournalError::MALFORMED_RECORD ? 1u : 0u;
    }
    return refused;
}

// ---------------------------------------------------------------------------
// Payload codecs
// ---------------------------------------------------------------------------

void test_decision_codec(const Original& o)
{
    const auto records = records_of(o);
    const r::RiskEvaluationResult& approved = o.results[0];
    const r::RiskEvaluationResult& rejected = o.results[6];  // RMS_PRICE_BAND.
    if (!approved.decision || !approved.request || !rejected.decision) {
        check(false, "fixture has an approval with a request and a rejection");
        return;
    }
    const d::RiskDecision& dec = *approved.decision;
    const d::OrderId client = approved.request->client_order_id();

    // The engine journals format version 2 with the request's client order ID.
    const a::JournalRecord& rec = records[o.decision_records[0] - 1u];
    const auto encoded = a::encode_risk_decision(dec, client);
    check(encoded.has_value() && encoded.value() == rec.payload,
          "journaled approval equals encode_risk_decision(decision, client order ID)");
    const auto entry = a::risk_decision_entry(dec, client);
    check(entry.has_value() && entry.value().payload == rec.payload &&
              entry.value().timestamp == dec.decided_at() &&
              entry.value().producer == dec.header().producer() &&
              entry.value().type == d::AuditEventType::RISK_DECISION,
          "risk_decision_entry fields");

    const auto decoded = a::decode_risk_decision(rec.payload);
    check(decoded.has_value(), "v2 approval decodes");
    if (decoded.has_value()) {
        const a::RiskDecisionRecord& v = decoded.value();
        check(
            v.format_version == 2 && v.contract_id == dec.header().id() &&
                v.producer == dec.header().producer() && v.sequence == dec.header().sequence() &&
                v.produced_at == dec.header().produced_at() && v.decision_id == dec.decision_id() &&
                v.intent_id == dec.intent_id() && v.type == d::RiskDecisionType::APPROVED &&
                !v.primary_code && v.secondary_codes.empty() && v.config == dec.config() &&
                v.decided_at == dec.decided_at() && v.expires_at == dec.expires_at() &&
                v.instrument == dec.terms().instrument() && v.strategy == dec.terms().strategy() &&
                v.side == dec.terms().side() && v.quantity == dec.terms().quantity() &&
                v.order_type == dec.terms().type() && v.limit_price == dec.terms().limit_price() &&
                v.time_in_force == dec.terms().time_in_force() && v.client_order_id == client,
            "v2 approval decodes field by field, with the client order ID");
    }

    const auto rejected_payload = a::encode_risk_decision(*rejected.decision, std::nullopt);
    if (!encoded.has_value() || !rejected_payload.has_value()) {
        check(false, "fixture decisions encode");
        return;
    }
    const auto rejected_decoded = a::decode_risk_decision(rejected_payload.value());
    check(rejected_decoded.has_value() && !rejected_decoded.value().client_order_id &&
              rejected_decoded.value().primary_code == rejected.decision->primary_code() &&
              rejected_decoded.value().secondary_codes == rejected.decision->secondary_codes(),
          "v2 rejection decodes without a client order ID");

    // Encoder rule: the client order ID is present, and valid, exactly for an approval.
    check(error_of(a::encode_risk_decision(dec, std::nullopt)) == a::JournalError::INVALID_ENTRY,
          "approval without a client order ID is INVALID_ENTRY");
    check(error_of(a::encode_risk_decision(dec, d::OrderId{0})) == a::JournalError::INVALID_ENTRY,
          "approval with client order ID zero is INVALID_ENTRY");
    check(error_of(a::encode_risk_decision(*rejected.decision, d::OrderId{5})) ==
              a::JournalError::INVALID_ENTRY,
          "rejection with a client order ID is INVALID_ENTRY");
    check(error_of(a::risk_decision_entry(dec, std::nullopt)) == a::JournalError::INVALID_ENTRY,
          "risk_decision_entry applies the same rule");

    // Version 1 (TPLAT-020 records) still decodes: v2 minus the last 9 bytes.
    for (const Bytes* v2 : {&rejected_payload.value(), &encoded.value()}) {
        Bytes v1(v2->begin(), v2->end() - 9);
        v1[0] = 1;
        const auto old = a::decode_risk_decision(v1);
        const auto now = a::decode_risk_decision(*v2);
        check(old.has_value() && now.has_value() && old.value().format_version == 1 &&
                  !old.value().client_order_id &&
                  old.value().decision_id == now.value().decision_id &&
                  old.value().secondary_codes == now.value().secondary_codes &&
                  old.value().limit_price == now.value().limit_price,
              "v1 payload decodes to the same fields without a client order ID");
        Bytes v1_long = v1;
        v1_long.push_back(0);
        check(error_of(a::decode_risk_decision(v1_long)) == a::JournalError::MALFORMED_RECORD,
              "v1 payload with a trailing byte is MALFORMED_RECORD");
    }

    // Strict decoding.
    const Bytes& good = encoded.value();
    const auto decode = [](const Bytes& b) { return a::decode_risk_decision(b); };
    check(prefixes_refused(good, decode) == good.size(),
          "every proper prefix of a v2 payload is MALFORMED_RECORD");
    const auto refused = [&](const Bytes& bytes, std::string_view what) {
        check(error_of(a::decode_risk_decision(bytes)) == a::JournalError::MALFORMED_RECORD,
              std::string{"decode refuses "} + std::string{what});
    };
    Bytes b = good;
    b.push_back(0);
    refused(b, "a trailing byte");
    for (const std::uint8_t version : {std::uint8_t{0}, std::uint8_t{3}, std::uint8_t{255}}) {
        b = good;
        b[0] = version;
        refused(b, "an unknown format version");
    }
    const std::size_t client_flag = good.size() - 9u;
    b = good;
    b[client_flag] = 2;
    refused(b, "a client order ID flag of 2");
    b = good;
    b[client_flag] = 0;
    refused(b, "a non-zero client order ID behind an absent flag");
    for (std::size_t i = client_flag + 1u; i < good.size(); ++i) {
        b[i] = 0;
    }
    refused(b, "an approval without a client order ID");
    b = good;
    for (std::size_t i = client_flag + 1u; i < good.size(); ++i) {
        b[i] = 0;
    }
    refused(b, "client order ID zero");
    b = good;
    b[49] = 2;
    refused(b, "an undefined decision type");
    b = good;
    b[51] = 3;
    refused(b, "a primary code behind an absent flag");
    b = rejected_payload.value();
    b[51] = static_cast<std::uint8_t>(d::all_rejection_codes.size());
    refused(b, "an undefined rejection code");
    b = rejected_payload.value();
    b[b.size() - 9u] = 1;
    b[b.size() - 1u] = 1;
    refused(b, "a rejection with a client order ID");
    b = good;
    b[good.size() - 10u] = 3;
    refused(b, "an undefined time in force");
}

void test_input_codec(const Original& o)
{
    const auto records = records_of(o);
    std::size_t round_trips = 0;
    for (std::size_t i = 0; i < o.inputs.size(); ++i) {
        const a::JournalRecord& rec = records[o.input_records[i] - 1u];
        const auto encoded = a::encode_risk_evaluation_input(o.inputs[i]);
        const auto decoded = a::decode_risk_evaluation_input(rec.payload);
        const bool ok = rec.type == d::AuditEventType::RISK_EVALUATION_INPUT &&
                        rec.producer == orchestration_producer && encoded.has_value() &&
                        encoded.value() == rec.payload && decoded.has_value() &&
                        decoded.value() == o.inputs[i];
        round_trips += ok ? 1u : 0u;
    }
    check(round_trips == o.inputs.size(),
          "every input record round-trips: encode == journaled payload, decode == record");

    const a::RiskEvaluationInputRecord& base = o.inputs[15];  // Market order, live IDs.
    check(base.intent.terms().type() == d::OrderType::MARKET &&
              base.live_client_order_ids.size() == 2u,
          "codec fixture is the market order with two live client order IDs");
    const auto good_result = a::encode_risk_evaluation_input(base);
    if (!good_result.has_value()) {
        check(false, "fixture input encodes");
        return;
    }
    const Bytes& good = good_result.value();
    const auto decode = [](const Bytes& b) { return a::decode_risk_evaluation_input(b); };
    check(prefixes_refused(good, decode) == good.size(),
          "every proper prefix of an input payload is MALFORMED_RECORD");
    const auto refused = [&](const Bytes& bytes, std::string_view what) {
        check(error_of(a::decode_risk_evaluation_input(bytes)) == a::JournalError::MALFORMED_RECORD,
              std::string{"input decode refuses "} + std::string{what});
    };
    Bytes b = good;
    b.push_back(0);
    refused(b, "a trailing byte");
    b = good;
    b[0] = 3;
    refused(b, "an unknown format version");
    b = good;
    b[0] = 0;
    refused(b, "format version 0");
    b = good;
    b[1] = 6;  // Between SHADOW (5) and HALTED (8).
    refused(b, "an undefined trading state");
    b = good;
    b[b.size() - 9u] = 5;  // Time health, before the 8-byte epoch.
    refused(b, "an undefined time health");
    // Offsets from the layout: 2 + 32 + 8 + 8 + 8 + 1 = 59 is the quantity.
    b = good;
    for (std::size_t i = 59; i < 67u; ++i) {
        b[i] = 0;
    }
    refused(b, "an intent its factory refuses (quantity zero)");
    b = good;
    b[69] = 1;  // Market order: limit flag (68) is 0; make the value non-zero.
    refused(b, "a value behind an absent limit-price flag");
    b = good;
    b[68] = 2;
    refused(b, "a limit-price flag of 2");

    // Values the encoder refuses.
    a::RiskEvaluationInputRecord bad = base;
    bad.trading_state = static_cast<State>(6);
    check(error_of(a::encode_risk_evaluation_input(bad)) == a::JournalError::INVALID_ENTRY,
          "encoder refuses an undefined trading state");
    bad = base;
    bad.time_health = static_cast<d::TimeHealth>(9);
    check(error_of(a::encode_risk_evaluation_input(bad)) == a::JournalError::INVALID_ENTRY,
          "encoder refuses an undefined time health");
    bad = base;
    bad.live_client_order_ids.assign(a::max_payload_bytes / 8u + 1u, d::OrderId{1});
    check(error_of(a::encode_risk_evaluation_input(bad)) == a::JournalError::INVALID_ENTRY,
          "encoder refuses a payload over max_payload_bytes");

    // A huge live-ID count in a short payload is refused without allocating it.
    // After the count: the IDs, four amounts, margin (1 + 16), kill switch,
    // execution health, time health, epoch (8).
    const std::size_t tail = 4u + 8u * base.live_client_order_ids.size() + 4u * 8u + 17u + 3u + 8u;
    const std::size_t count_offset = good.size() - tail;
    b = good;
    for (std::size_t i = count_offset; i < count_offset + 4u; ++i) {
        b[i] = 0xFF;
    }
    refused(b, "a live client order ID count beyond the payload");

    // Absent margin round-trips; a margin value behind the absent flag does not.
    a::RiskEvaluationInputRecord no_margin = base;
    no_margin.margin.reset();
    const auto nm = a::encode_risk_evaluation_input(no_margin);
    if (nm.has_value()) {
        const auto back = a::decode_risk_evaluation_input(nm.value());
        check(back.has_value() && back.value() == no_margin, "absent margin round-trips");
        b = nm.value();
        b[b.size() - 12u] = 1;  // Last byte of margin required.
        refused(b, "a margin value behind an absent flag");
    } else {
        check(false, "input without margin encodes");
    }

    // The kill-switch epoch (format version 2, TPLAT-052): the last 8 bytes,
    // little-endian; zero round-trips (it is what RMS saw); absent is refused.
    check(good[0] == 2u && good.size() >= 8u && good[good.size() - 8u] == 1u &&
              std::all_of(good.end() - 7, good.end(), [](std::uint8_t v) { return v == 0u; }),
          "input payload is version 2 and ends with epoch 1");
    for (const std::uint64_t value : {std::uint64_t{0}, std::uint64_t{2}, ~std::uint64_t{0}}) {
        a::RiskEvaluationInputRecord with_epoch = base;
        with_epoch.kill_switch_epoch = d::KillSwitchEpoch{value};
        const auto enc = a::encode_risk_evaluation_input(with_epoch);
        const auto back = enc.has_value() ? a::decode_risk_evaluation_input(enc.value())
                                          : a::decode_risk_evaluation_input(Bytes{});
        check(back.has_value() && back.value() == with_epoch &&
                  back.value().kill_switch_epoch == d::KillSwitchEpoch{value},
              "epoch " + std::to_string(value) + " round-trips");
    }
    bad = base;
    bad.kill_switch_epoch.reset();
    check(error_of(a::encode_risk_evaluation_input(bad)) == a::JournalError::INVALID_ENTRY,
          "encoder refuses an input without an epoch");
    // Version 1: the same fields without the epoch.
    b = good;
    b.resize(b.size() - 8u);
    b[0] = 1;
    const auto v1 = a::decode_risk_evaluation_input(b);
    a::RiskEvaluationInputRecord without_epoch = base;
    without_epoch.kill_switch_epoch.reset();
    check(v1.has_value() && v1.value() == without_epoch,
          "version 1 payload decodes to the same fields without an epoch");
    b.push_back(0);
    refused(b, "a version 1 payload with a trailing byte");
    b = good;
    b[0] = 1;
    refused(b, "a version 1 payload that carries an epoch");
    b = good;
    b.pop_back();
    refused(b, "a version 2 payload with a short epoch");

    const auto entry = a::risk_evaluation_input_entry(base, d::Timestamp{123}, d::ProducerId{9});
    check(entry.has_value() && entry.value().type == d::AuditEventType::RISK_EVALUATION_INPUT &&
              entry.value().timestamp == d::Timestamp{123} &&
              entry.value().producer == d::ProducerId{9} && entry.value().payload == good,
          "risk_evaluation_input_entry fields");
}

void test_lifecycle_codec(const Original& o)
{
    const auto records = records_of(o);
    const std::string text = config_text();
    const auto sha = *r::config_text_sha256(text);
    const auto parsed = r::parse_risk_config(text, base_approval());
    const auto expected_validation = r::config_lifecycle_record(a::ConfigLifecycleStage::VALIDATION,
                                                                sha, base_approval(), parsed);
    const auto decoded = a::decode_config_lifecycle(records[0].payload);
    check(expected_validation && decoded.has_value() && decoded.value() == *expected_validation,
          "VALIDATION record decodes to the record the loader built");
    const auto activation = a::decode_config_lifecycle(records[1].payload);
    check(activation.has_value() &&
              activation.value().stage == a::ConfigLifecycleStage::ACTIVATION &&
              activation.value().outcome == a::ConfigLifecycleOutcome::ACCEPTED &&
              activation.value().config == o.loaded->record,
          "ACTIVATION record decodes with the loaded config record");

    // A rejection (self-approval) round-trips with its reason.
    const auto self = r::parse_risk_config(text, base_approval("AUTHOR-A"));
    const auto rejected = r::config_lifecycle_record(a::ConfigLifecycleStage::VALIDATION, sha,
                                                     base_approval("AUTHOR-A"), self);
    if (rejected) {
        const auto encoded = a::encode_config_lifecycle(*rejected);
        const auto back = encoded.has_value() ? a::decode_config_lifecycle(encoded.value())
                                              : a::decode_config_lifecycle(Bytes{});
        check(back.has_value() && back.value() == *rejected &&
                  back.value().reason ==
                      static_cast<std::uint8_t>(r::ConfigLoadError::SELF_APPROVAL),
              "REJECTED lifecycle record round-trips with its reason");
    } else {
        check(false, "self-approval lifecycle record built");
    }

    const Bytes& good = records[1].payload;
    const auto decode = [](const Bytes& b) { return a::decode_config_lifecycle(b); };
    check(prefixes_refused(good, decode) == good.size(),
          "every proper prefix of a lifecycle payload is MALFORMED_RECORD");
    const auto refused = [&](const Bytes& bytes, std::string_view what) {
        check(error_of(a::decode_config_lifecycle(bytes)) == a::JournalError::MALFORMED_RECORD,
              std::string{"lifecycle decode refuses "} + std::string{what});
    };
    Bytes b = good;
    b.push_back(0);
    refused(b, "a trailing byte");
    b = good;
    b[0] = 2;
    refused(b, "an unknown format version");
    b = good;
    b[1] = 3;
    refused(b, "an undefined stage");
    b = good;
    b[2] = 2;
    refused(b, "an undefined outcome");
    b = good;
    b[3] = 1;
    refused(b, "a reason with ACCEPTED");
    b = good;
    b[4] = 1;
    refused(b, "a reason value behind an absent flag");
    b = good;
    b[5] = 2;
    refused(b, "a key flag of 2");
}

// ---------------------------------------------------------------------------
// Replay
// ---------------------------------------------------------------------------

void test_replay_reproduces(const Original& o)
{
    const auto records = records_of(o);
    d::ManualClock clock{d::Timestamp{0}};
    const d::TradingStateMachine host = replay_host();
    const auto result = replay(o.journal, o.journal.head(), config_text(), clock, host);
    check(result.has_value(), "replay of the fixture journal succeeds: " + describe(result));
    if (!result.has_value()) {
        return;
    }
    const rp::ReplayReport& rep = result.value();
    check(rep.recorded_decisions_digest == decisions_digest(records),
          "recorded digest equals an independent SHA-256 over the journaled decisions");
    check(rep.replayed_decisions_digest == rep.recorded_decisions_digest,
          "replayed decisions hash identically (bit-for-bit)");
    check(!rep.recorded_decisions_digest.is_zero(), "digest is not the zero placeholder");
    check(rep.build == build_identity(), "report carries the build identity (R8)");
    check(rep.head == o.journal.head(), "report carries the verified head");
    check(rep.config == o.loaded->record, "report carries the activated config record");
    check(rep.records == records.size(), "every record read");
    check(rep.evaluations == o.results.size(), "every input re-evaluated");
    check(rep.approvals == approvals_of(o) && rep.approvals == 7u, "seven approvals reproduced");
    check(rep.rejections == o.results.size() - approvals_of(o), "every rejection reproduced");
    check(rep.other_records == o.alerts + o.lifecycle_records,
          "ALERT and CONFIG_LIFECYCLE records passed through");
    check(rep.last_record_time == records.back().timestamp &&
              clock.peek() == records.back().timestamp,
          "the clock ends at the last record's time");
    check(host.reachable_state() == State::REPLAY, "host stays in REPLAY (never applied)");
}

void test_determinism(const std::vector<Step>& steps, const Original& o)
{
    const auto first = replay(o.journal, o.journal.head(), config_text());
    const auto repeat = replay(o.journal, o.journal.head(), config_text());
    check(first.has_value() && repeat.has_value() && first.value() == repeat.value(),
          "two independent replays produce identical reports and digests");

    const BytesReader copy{o.journal.bytes()};
    const auto from_bytes = replay(copy, o.journal.head(), config_text());
    check(first.has_value() && from_bytes.has_value() && first.value() == from_bytes.value(),
          "replay of a byte copy of the journal produces the identical report");

    const auto again = run_original(steps);
    check(again->ok && again->journal.bytes() == o.journal.bytes(),
          "the same inputs, config, and build produce a byte-identical journal");
}

void test_tamper_detection(const Original& o)
{
    const Bytes& bytes = o.journal.bytes();
    std::size_t cases = 0;
    std::size_t failed_closed = 0;
    std::size_t chain_errors = 0;
    for (std::size_t offset = 0; offset < bytes.size(); offset += 13u) {
        Bytes tampered = bytes;
        tampered[offset] = static_cast<std::uint8_t>(tampered[offset] ^ (1u << (offset % 8u)));
        const BytesReader reader{std::move(tampered)};
        const auto result = replay(reader, o.journal.head(), config_text());
        ++cases;
        if (!result.has_value() && result.failure().error == RError::JOURNAL_INVALID &&
            result.failure().journal_failure) {
            ++failed_closed;
            const a::JournalError e = result.failure().journal_failure->error;
            chain_errors += e == a::JournalError::CORRUPTED_CHAIN ||
                                    e == a::JournalError::MALFORMED_RECORD ||
                                    e == a::JournalError::TRUNCATED_RECORD
                                ? 1u
                                : 0u;
        }
    }
    check(cases > 100u && failed_closed == cases,
          "every single-bit flip fails closed with JOURNAL_INVALID (" + std::to_string(cases) +
              " flips)");
    check(chain_errors == cases,
          "each flip is CORRUPTED_CHAIN, MALFORMED_RECORD, or TRUNCATED_RECORD");

    // A bit flip inside a decision payload is CORRUPTED_CHAIN at that record.
    const auto records = records_of(o);
    const std::uint64_t target = o.decision_records[4];
    std::size_t offset = 0;
    for (std::uint64_t n = 1; n < target; ++n) {
        offset += a::record_overhead_bytes + records[n - 1u].payload.size();
    }
    Bytes tampered = bytes;
    // Record prefix (8), body fields before the payload (29), payload byte 3.
    const std::size_t flip = offset + a::record_prefix_bytes + 29u + 3u;
    tampered[flip] = static_cast<std::uint8_t>(tampered[flip] ^ 0x01u);
    const BytesReader reader{std::move(tampered)};
    const auto result = replay(reader, o.journal.head(), config_text());
    check(!result.has_value() && result.failure().error == RError::JOURNAL_INVALID &&
              result.failure().journal_failure &&
              result.failure().journal_failure->error == a::JournalError::CORRUPTED_CHAIN &&
              result.failure().record_number == target,
          "payload bit flip in a decision is CORRUPTED_CHAIN at that record: " + describe(result));

    // A payload that does not decode, in a valid chain: MALFORMED_PAYLOAD.
    auto entries = entries_of(o);
    entries[static_cast<std::size_t>(o.decision_records[2] - 1u)].payload.pop_back();
    const auto malformed = replay_entries(entries);
    check(!malformed.has_value() && malformed.failure().error == RError::MALFORMED_PAYLOAD &&
              malformed.failure().journal_failure &&
              malformed.failure().journal_failure->error == a::JournalError::MALFORMED_RECORD &&
              malformed.failure().record_number == o.decision_records[2],
          "truncated decision payload in a re-sealed chain is MALFORMED_PAYLOAD: " +
              describe(malformed));
}

void test_head_anchor(const Original& o)
{
    const auto records = records_of(o);
    const a::JournalHead head = o.journal.head();
    const auto head_error = [](const rp::ReplayResult& res) {
        return !res.has_value() && res.failure().error == RError::JOURNAL_INVALID &&
               res.failure().journal_failure &&
               res.failure().journal_failure->error == a::JournalError::HEAD_MISMATCH;
    };

    // Truncated by whole records: a valid chain that ends early.
    const Bytes& bytes = o.journal.bytes();
    std::size_t keep = 0;
    for (std::size_t n = 0; n + 3u < records.size(); ++n) {
        keep += a::record_overhead_bytes + records[n].payload.size();
    }
    const BytesReader truncated{
        Bytes(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(keep))};
    check(truncated.read_all().has_value(), "truncated journal is itself a valid chain");
    const auto t = replay(truncated, head, config_text());
    check(head_error(t), "journal truncated by three records is HEAD_MISMATCH: " + describe(t));

    // Divergent anchor: same count, different hash.
    d::Sha256Digest::Bytes altered = head.last_hash.bytes();
    altered[0] = static_cast<std::uint8_t>(altered[0] ^ 0x80u);
    const auto h = replay(o.journal, a::JournalHead{head.record_count, d::Sha256Digest{altered}},
                          config_text());
    check(head_error(h), "altered expected head hash is HEAD_MISMATCH: " + describe(h));

    // Records after the anchor, an anchor beyond the journal, and genesis.
    const auto earlier = replay(
        o.journal, a::head_of(std::vector<a::JournalRecord>(records.begin(), records.end() - 1)),
        config_text());
    check(head_error(earlier),
          "records after the expected head are HEAD_MISMATCH: " + describe(earlier));
    const auto beyond =
        replay(o.journal, a::JournalHead{head.record_count + 1u, head.last_hash}, config_text());
    check(head_error(beyond), "expected head beyond the journal is HEAD_MISMATCH");
    const auto genesis = replay(o.journal, a::JournalHead::genesis(), config_text());
    check(head_error(genesis), "genesis anchor on a non-empty journal is HEAD_MISMATCH");

    // A torn last record is refused by the reader.
    const BytesReader torn{Bytes(bytes.begin(), bytes.end() - 1)};
    const auto tr = replay(torn, head, config_text());
    check(!tr.has_value() && tr.failure().error == RError::JOURNAL_INVALID &&
              tr.failure().journal_failure &&
              tr.failure().journal_failure->error == a::JournalError::TRUNCATED_RECORD,
          "torn last record is TRUNCATED_RECORD: " + describe(tr));

    check(replay(o.journal, head, config_text()).has_value(), "the exact head passes");
}

void test_config_binding(const Original& o)
{
    const a::JournalHead head = o.journal.head();
    const auto mismatch = [&](const std::string& text, std::string_view what) {
        expect_failure(replay(o.journal, head, text), RError::CONFIG_MISMATCH, what,
                       std::uint64_t{2});
    };
    const std::string text = config_text();
    const std::size_t pos = text.find("max_position = 500");
    std::string loosened = text;
    loosened.replace(pos, 18, "max_position = 900");
    mismatch(loosened, "a limit changed in the text");
    mismatch(config_text("Different comment."), "only the comment changed");
    mismatch(text.substr(0, text.size() - 1), "the final LF removed");
    mismatch(text + "\n", "a blank line appended");
    mismatch("", "empty text");

    // A re-sealed text (new checksum), still not the journaled text.
    r::RiskConfig c = base_config();
    c.max_position = d::Quantity{900};
    c.checksum = r::compute_config_checksum(c);
    std::string resealed = loosened;
    const std::size_t sum = resealed.find("checksum = ");
    resealed.replace(sum + 11, 64, hex(*c.checksum));
    mismatch(resealed, "a re-sealed text with a new checksum");

    const auto entries = entries_of(o);
    const auto lifecycle = a::decode_config_lifecycle(entries[1].payload);
    if (!lifecycle.has_value() || !lifecycle.value().config) {
        check(false, "activation record decodes");
        return;
    }
    const auto with_activation = [&](const a::ConfigLifecycleRecord& forged) {
        auto edited = entries;
        const auto payload = a::encode_config_lifecycle(forged);
        check(payload.has_value(), "forged lifecycle record encodes");
        if (payload.has_value()) {
            edited[1].payload = payload.value();
        }
        return replay_entries(edited);
    };

    // The journaled config record differs from what the text loads to.
    a::ConfigLifecycleRecord forged = lifecycle.value();
    d::Sha256Digest::Bytes other = forged.config->checksum.bytes();
    other[5] = static_cast<std::uint8_t>(other[5] ^ 0x10u);
    forged.config = d::ConfigRecord{forged.config->version, d::Sha256Digest{other}};
    expect_failure(with_activation(forged), RError::CONFIG_MISMATCH,
                   "journaled config record differs from the loaded text", std::uint64_t{2});

    // The journaled approval is a self-approval: the loader refuses it.
    forged = lifecycle.value();
    forged.approver = "AUTHOR-A";
    const auto self = with_activation(forged);
    check(!self.has_value() && self.failure().error == RError::CONFIG_REJECTED &&
              self.failure().config_failure &&
              self.failure().config_failure->error == r::ConfigLoadError::SELF_APPROVAL,
          "journaled self-approval is CONFIG_REJECTED (SELF_APPROVAL): " + describe(self));

    // A change record ID that is not an identifier.
    forged = lifecycle.value();
    forged.change_record_id = "";
    expect_failure(with_activation(forged), RError::CONFIG_MISMATCH,
                   "journaled change record ID that is not an identifier", std::uint64_t{2});

    // Activation recorded before the effective time.
    auto edited = entries;
    edited[0].timestamp = d::Timestamp{effective_time - 1};
    edited[1].timestamp = d::Timestamp{effective_time - 1};
    const auto early = replay_entries(edited);
    check(!early.has_value() && early.failure().error == RError::CONFIG_REJECTED &&
              early.failure().config_failure &&
              early.failure().config_failure->error == r::ConfigLoadError::NOT_YET_EFFECTIVE,
          "activation before effective_from is CONFIG_REJECTED (NOT_YET_EFFECTIVE): " +
              describe(early));

    // Only a VALIDATION record, no activation: nothing may be evaluated.
    edited = entries;
    edited.erase(edited.begin() + 1);
    expect_failure(replay_entries(edited), RError::CONFIG_NOT_ACTIVATED,
                   "no ACTIVATION record before the first input", o.input_records[0] - 1u);

    // A journal with only the config records replays with no decisions.
    const std::vector<a::JournalEntry> config_only(entries.begin(), entries.begin() + 2);
    const auto empty_run = replay_entries(config_only);
    check(empty_run.has_value() && empty_run.value().evaluations == 0u &&
              empty_run.value().recorded_decisions_digest ==
                  *a::sha256(std::span<const std::uint8_t>{}) &&
              !empty_run.value().state.next_identity,
          "config-only journal: no decisions, empty-input digest, no next identity");
    expect_failure(replay_entries({}), RError::CONFIG_NOT_ACTIVATED, "empty journal");
}

void test_clock(const Original& o)
{
    const auto records = records_of(o);
    const a::JournalHead head = o.journal.head();
    const d::TradingStateMachine host = replay_host();

    // Starting exactly at the first record is allowed; one ns later is not.
    d::ManualClock at_first{records.front().timestamp};
    check(replay(o.journal, head, config_text(), at_first, host).has_value(),
          "clock starting at the first record's time is accepted");
    d::ManualClock late{d::Timestamp{records.front().timestamp.nanoseconds_since_epoch() + 1}};
    expect_failure(replay(o.journal, head, config_text(), late, host), RError::CLOCK_REGRESSION,
                   "clock starting after the first record", std::uint64_t{1});

    // Rerunning on the same clock (now at the last record) regresses.
    d::ManualClock reused{d::Timestamp{0}};
    check(replay(o.journal, head, config_text(), reused, host).has_value(), "first run on a clock");
    expect_failure(replay(o.journal, head, config_text(), reused, host), RError::CLOCK_REGRESSION,
                   "second run on the same clock", std::uint64_t{1});

    // An auto-stepping clock would drift on every RMS reading.
    auto stepping = d::ManualClock::with_auto_step(d::Timestamp{0}, d::Duration{1});
    if (stepping) {
        expect_failure(replay(o.journal, head, config_text(), *stepping, host),
                       RError::INVALID_CLOCK, "auto-step clock");
    }

    // The evaluation reading is the decision's own time: step 15 was decided
    // 1 ms after its input record, and replay reproduced that decision.
    const std::uint64_t input_n = o.input_records[14];
    const std::uint64_t decision_n = o.decision_records[14];
    check(decision_n == input_n + 1u &&
              records[decision_n - 1u].timestamp.nanoseconds_since_epoch() -
                      records[input_n - 1u].timestamp.nanoseconds_since_epoch() ==
                  millisecond &&
              o.results[14].decision &&
              o.results[14].decision->decided_at() == records[decision_n - 1u].timestamp,
          "fixture: a decision 1 ms after its input, decided at its record time");

    bool monotonic = true;
    bool equal_seen = false;
    for (std::size_t i = 1; i < records.size(); ++i) {
        monotonic = monotonic && !(records[i].timestamp < records[i - 1u].timestamp);
        equal_seen = equal_seen || records[i].timestamp == records[i - 1u].timestamp;
    }
    check(monotonic && equal_seen, "fixture record times never decrease and include equal steps");
}

// ---------------------------------------------------------------------------
// Monotonic journal time (TPLAT-067)
// ---------------------------------------------------------------------------

// `entries` appended through a writer: an entry earlier than the record
// before it is stored after a CLOCK_REGRESSION record, both at that time.
a::MemoryJournal written(const std::vector<a::JournalEntry>& entries)
{
    a::MemoryJournal journal;
    for (const a::JournalEntry& entry : entries) {
        check(journal.append(entry).has_value(), "writer appends the entry");
    }
    return journal;
}

d::Timestamp earlier(d::Timestamp t, std::int64_t ns)
{
    return d::Timestamp{t.nanoseconds_since_epoch() - ns};
}

void test_monotonic_time(const Original& o)
{
    const auto baseline = replay(o.journal, o.journal.head(), config_text());
    check(baseline.has_value(), "monotonic: baseline replay");
    if (!baseline.has_value()) {
        return;
    }

    // A non-RMS record from a clock that stepped back one second: stored after
    // its evidence, at the previous record's time; replay reproduces every
    // decision and passes both records through.
    {
        auto entries = entries_of(o);
        const std::size_t after = o.decision_records[3] - 1u;
        const a::JournalEntry alert{earlier(entries[after].timestamp, second), d::ProducerId{77},
                                    d::AuditEventType::ALERT, Bytes{1}};
        entries.insert(entries.begin() + static_cast<std::ptrdiff_t>(after + 1u), alert);
        const a::MemoryJournal journal = written(entries);
        const auto records = journal.read_all();
        const auto order = records.has_value() ? std::optional{a::check_time_order(records.value())}
                                               : std::nullopt;
        check(records.has_value() && records.value().size() == entries.size() + 1u && order &&
                  order->has_value() && order->value().clock_regressions == 1u &&
                  order->value().backward_steps == 0u,
              "monotonic: one evidence record, no backward step");
        check(records.has_value() &&
                  records.value()[after + 1u].type == d::AuditEventType::CLOCK_REGRESSION &&
                  records.value()[after + 2u].type == d::AuditEventType::ALERT &&
                  records.value()[after + 2u].timestamp == records.value()[after].timestamp,
              "monotonic: the alert is clamped to the previous record's time");
        const auto run = replay(journal, journal.head(), config_text());
        check(run.has_value() && run.value().evaluations == baseline.value().evaluations &&
                  run.value().recorded_decisions_digest ==
                      baseline.value().recorded_decisions_digest &&
                  run.value().replayed_decisions_digest ==
                      baseline.value().recorded_decisions_digest &&
                  run.value().other_records == baseline.value().other_records + 2u,
              "monotonic: replay reproduces every decision: " + describe(run));
        const auto again = replay(journal, journal.head(), config_text());
        check(run.has_value() && again.has_value() && run.value() == again.value(),
              "monotonic: replay of the written journal is deterministic");
    }

    // An evaluation input whose clock stepped back: its record time is not the
    // reading RMS used, so replay refuses it. Without the writer (a journal
    // written before TPLAT-067) the same edit fails as it always did.
    {
        auto entries = entries_of(o);
        const std::size_t input = o.input_records[7] - 1u;
        entries[input].timestamp = earlier(entries[input - 1u].timestamp, 1);
        const a::MemoryJournal journal = written(entries);
        expect_failure(replay(journal, journal.head(), config_text()), RError::CLOCK_REGRESSION,
                       "monotonic: a clamped evaluation input", o.input_records[7] + 1u);
        expect_failure(replay_entries(entries), RError::CLOCK_REGRESSION,
                       "monotonic: a pre-TPLAT-067 journal going backward", o.input_records[7]);
    }

    // The same for a decision and for the config activation.
    {
        auto entries = entries_of(o);
        const std::size_t decision = o.decision_records[3] - 1u;
        entries[decision].timestamp = earlier(entries[decision - 1u].timestamp, 1);
        const a::MemoryJournal journal = written(entries);
        expect_failure(replay(journal, journal.head(), config_text()), RError::CLOCK_REGRESSION,
                       "monotonic: a clamped decision", o.decision_records[3] + 1u);
    }
    {
        auto entries = entries_of(o);
        std::optional<std::size_t> activation;
        for (std::size_t i = 1; i < entries.size() && !activation; ++i) {
            if (entries[i].type != d::AuditEventType::CONFIG_LIFECYCLE) {
                continue;
            }
            const auto lc = a::decode_config_lifecycle(entries[i].payload);
            if (lc.has_value() && lc.value().stage == a::ConfigLifecycleStage::ACTIVATION) {
                activation = i;
            }
        }
        check(activation.has_value(), "monotonic: fixture has an activation after record 1");
        if (activation) {
            entries[*activation].timestamp = earlier(entries[*activation - 1u].timestamp, 1);
            const a::MemoryJournal journal = written(entries);
            expect_failure(replay(journal, journal.head(), config_text()), RError::CLOCK_REGRESSION,
                           "monotonic: a clamped activation", std::uint64_t{*activation + 2u});
        }
    }

    // Evidence that does not match the record after it is malformed.
    {
        auto entries = entries_of(o);
        const std::size_t input = o.input_records[2] - 1u;
        const auto payload = a::encode_clock_regression(
            a::ClockRegressionRecord{earlier(entries[input].timestamp, 1), entries[input].timestamp,
                                     d::AuditEventType::ALERT});
        check(payload.has_value(), "monotonic: evidence payload encodes");
        if (payload.has_value()) {
            entries.insert(entries.begin() + static_cast<std::ptrdiff_t>(input),
                           a::JournalEntry{entries[input].timestamp, entries[input].producer,
                                           d::AuditEventType::CLOCK_REGRESSION, payload.value()});
            expect_failure(replay_entries(entries), RError::MALFORMED_PAYLOAD,
                           "monotonic: evidence naming another type", o.input_records[2]);
        }
    }
}

void test_state_reconstruction(const std::vector<Step>& steps, const Original& o)
{
    const auto result = replay(o.journal, o.journal.head(), config_text());
    if (!result.has_value()) {
        check(false, "replay succeeds: " + describe(result));
        return;
    }
    const rp::ReconstructedRmsState& state = result.value().state;

    // Seen intents (INV-12): every evaluated intent, ascending.
    std::set<std::uint64_t> intents;
    for (const Step& s : steps) {
        intents.insert(s.intent);
    }
    std::vector<d::IntentId> expected_intents;
    for (const std::uint64_t id : intents) {
        expected_intents.push_back(d::IntentId{id});
    }
    check(state.seen_intent_ids == expected_intents, "seen intent IDs reconstructed");

    // Rate window: approvals in (last decision - 1 s, last decision].
    const d::Timestamp last = o.results.back().decision->decided_at();
    std::vector<d::Timestamp> window;
    for (const auto& res : o.results) {
        if (res.status == r::EvaluationStatus::APPROVED &&
            res.decision->decided_at().nanoseconds_since_epoch() >
                last.nanoseconds_since_epoch() - 1'000 * millisecond) {
            window.push_back(res.decision->decided_at());
        }
    }
    check(state.approvals_in_window == window && window.size() == 1u,
          "approvals in the rate window reconstructed");

    // Counters: one past everything used, including request headers.
    const r::EngineIdentity next = continuing_identity(o);
    check(state.next_identity && state.next_identity->producer == next.producer &&
              state.next_identity->contract_id == next.first_contract_id &&
              state.next_identity->sequence == next.first_sequence &&
              state.next_identity->decision_id == next.first_decision_id &&
              state.next_identity->client_order_id == next.first_client_order_id &&
              next.first_client_order_id == d::OrderId{9'007},
          "next engine identity is max seen + 1 for every counter");

    // The fixture's history-dependent decisions were reproduced; they need
    // the seen intents and the rate window of the whole run.
    check(o.results[rate_limit_step].decision->primary_code() == Code::RMS_ORDER_RATE &&
              o.results[late_duplicate_step].decision->primary_code() == Code::RMS_DUPLICATE_INTENT,
          "fixture: rate limit, and a duplicate seventeen decisions later");

    // An original engine that lost its state (a naive restart) decided
    // differently; replay, which keeps the state, finds that decision.
    for (const std::size_t restart : {rate_limit_step, late_duplicate_step}) {
        OriginalOptions options;
        options.restart_before = restart;
        std::vector<Step> unchecked = steps;
        for (Step& s : unchecked) {
            s.check_expected = false;
        }
        const auto stateless = run_original(unchecked, options);
        check(stateless->results[restart].status == r::EvaluationStatus::APPROVED,
              "stateless original approves step " + std::to_string(restart + 1));
        const auto res = replay(stateless->journal, stateless->journal.head(), config_text());
        check(!res.has_value() && res.failure().error == RError::DECISION_MISMATCH &&
                  res.failure().record_number == stateless->decision_records[restart] &&
                  res.failure().mismatch &&
                  res.failure().mismatch->record_number == stateless->decision_records[restart] &&
                  res.failure().mismatch->recorded_payload !=
                      res.failure().mismatch->replayed_payload &&
                  res.failure().mismatch->first_differing_byte <
                      res.failure().mismatch->recorded_payload.size(),
              "replay reports the first decision a stateless engine got wrong (step " +
                  std::to_string(restart + 1) + "): " + describe(res));
    }

    // A successor engine seeded with the next identity reuses no ID.
    if (!state.next_identity) {
        return;
    }
    Original scratch;
    scratch.clock.set_time(d::Timestamp{last.nanoseconds_since_epoch() + second});
    r::RiskEngine successor{scratch.journal, scratch.clock, o.loaded->config, o.loaded->record,
                            state.next_identity->engine_identity()};
    Step fresh = approve(100);
    for (const auto& res : o.results) {
        if (res.request) {
            fresh.live.push_back(res.request->client_order_id().value());
        }
    }
    const a::RiskEvaluationInputRecord in = make_input(scratch, fresh);
    const r::RiskInputs inputs{in.intent,
                               in.market,
                               in.position,
                               in.working_buy_quantity,
                               in.working_sell_quantity,
                               in.open_order_count,
                               in.unresolved_order_count,
                               std::span<const d::OrderId>{in.live_client_order_ids},
                               in.gross_exposure,
                               in.net_exposure,
                               in.daily_loss,
                               in.drawdown,
                               r::MarginView{money("10000"), money("100")},
                               false,
                               d::KillSwitchEpoch{1},
                               r::ExecutionHealth::HEALTHY,
                               d::TimeHealth::RELIABLE};
    const auto res = successor.evaluate_order(inputs, State::PAPER);
    check(res.status == r::EvaluationStatus::APPROVED && res.request && res.decision &&
              res.request->client_order_id() == next.first_client_order_id &&
              res.decision->header().id() == next.first_contract_id &&
              res.decision->decision_id() == next.first_decision_id,
          "successor seeded with the next identity approves without reusing an ID");
}

void test_preconditions(const Original& o)
{
    const a::JournalHead head = o.journal.head();
    const d::TradingStateMachine host = replay_host();
    const auto with_build = [&](const rp::BuildIdentity& build) {
        d::ManualClock clock{d::Timestamp{0}};
        return replay(o.journal, head, config_text(), clock, host, build);
    };
    const std::string max_field(rp::max_build_field_bytes, 'a');
    check(with_build(rp::BuildIdentity{max_field, max_field}).has_value(),
          "build fields of max_build_field_bytes are accepted");
    expect_failure(with_build(rp::BuildIdentity{"", "cl"}), RError::INVALID_BUILD_IDENTITY,
                   "empty source SHA");
    expect_failure(with_build(rp::BuildIdentity{"abc", ""}), RError::INVALID_BUILD_IDENTITY,
                   "empty compiler ID");
    expect_failure(with_build(rp::BuildIdentity{max_field + "a", "cl"}),
                   RError::INVALID_BUILD_IDENTITY, "source SHA too long");
    expect_failure(with_build(rp::BuildIdentity{"abc", "cl\n"}), RError::INVALID_BUILD_IDENTITY,
                   "compiler ID with a control character");

    // The host must be in REPLAY.
    const auto boot = d::TradingStateMachine::start(d::StartupMode::REPLAY, d::Timestamp{0});
    d::ManualClock clock{d::Timestamp{0}};
    expect_failure(replay(o.journal, head, config_text(), clock, boot), RError::NOT_IN_REPLAY,
                   "host in BOOT");
    auto warmup = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, d::Timestamp{0});
    const auto w1 =
        warmup.apply(d::TradingInput::signal(d::TradingEvent::CONFIG_LOADED, d::Timestamp{0}));
    const auto w2 =
        warmup.apply(d::TradingInput::signal(d::TradingEvent::SELF_TESTS_PASSED, d::Timestamp{0}));
    check(w1.outcome == d::TradingTransitionOutcome::APPLIED &&
              w2.outcome == d::TradingTransitionOutcome::APPLIED &&
              warmup.reachable_state() == State::DATA_WARMUP,
          "market-data host is in DATA_WARMUP");
    expect_failure(replay(o.journal, head, config_text(), clock, warmup), RError::NOT_IN_REPLAY,
                   "host in DATA_WARMUP");

    // Without an approval the first client order ID is unknown; it matters
    // only when an input lists live client order IDs.
    std::vector<Step> no_approval;
    for (std::uint64_t i = 1; i <= 3u; ++i) {
        Step s = reject(i, Code::RMS_KILL_SWITCH);
        s.kill = true;
        no_approval.push_back(s);
    }
    const auto quiet = run_original(no_approval);
    const auto ok = replay(quiet->journal, quiet->journal.head(), config_text());
    check(ok.has_value() && ok.value().approvals == 0u && ok.value().evaluations == 3u &&
              !ok.value().state.next_identity,
          "rejections only, no live IDs: replays; no next identity");
    no_approval[1].live = {1'234};
    const auto listed = run_original(no_approval);
    expect_failure(replay(listed->journal, listed->journal.head(), config_text()),
                   RError::IDENTITY_UNDETERMINED, "rejections only, with live client order IDs");
}

// ---------------------------------------------------------------------------
// Negative controls: semantic tampering in a re-sealed chain
// ---------------------------------------------------------------------------

struct Mutation {
    std::string_view name;
    std::function<void(std::vector<a::JournalEntry>&)> edit;
    RError expected;
    std::optional<std::uint64_t> record;  // Expected record number, if fixed.
};

// Rebuilds an input record's payload with `change` applied.
void edit_input(a::JournalEntry& entry,
                const std::function<void(a::RiskEvaluationInputRecord&)>& change)
{
    const auto decoded = a::decode_risk_evaluation_input(entry.payload);
    check(decoded.has_value(), "negative control: input decodes");
    if (!decoded.has_value()) {
        return;
    }
    a::RiskEvaluationInputRecord record = decoded.value();
    change(record);
    const auto encoded = a::encode_risk_evaluation_input(record);
    check(encoded.has_value(), "negative control: input re-encodes");
    if (encoded.has_value()) {
        entry.payload = encoded.value();
    }
}

void put_u64_at(Bytes& b, std::size_t offset, std::uint64_t v)
{
    for (std::size_t i = 0; i < 8u; ++i) {
        b[offset + i] = static_cast<std::uint8_t>(v >> (8u * i));
    }
}

void test_negative_controls(const Original& o)
{
    const auto base = entries_of(o);
    const auto in = [&](std::size_t step) {
        return static_cast<std::ptrdiff_t>(o.input_records[step] - 1u);
    };
    const auto dec = [&](std::size_t step) {
        return static_cast<std::ptrdiff_t>(o.decision_records[step] - 1u);
    };
    using Entries = std::vector<a::JournalEntry>;
    const auto at = [](Entries& e, std::ptrdiff_t i) -> a::JournalEntry& {
        return e[static_cast<std::size_t>(i)];
    };

    const std::vector<Mutation> table{
        {"m01 rejection's primary code altered",
         [&](Entries& e) {
             at(e, dec(6)).payload[51] = static_cast<std::uint8_t>(Code::RMS_MARGIN);
         },
         RError::DECISION_MISMATCH, o.decision_records[6]},
        {"m02 input quantity altered",
         [&](Entries& e) {
             edit_input(at(e, in(0)), [](a::RiskEvaluationInputRecord& rec) {
                 const d::OrderTerms& t = rec.intent.terms();
                 const auto terms =
                     d::OrderTerms::create(t.instrument(), t.strategy(), t.side(), d::Quantity{20},
                                           t.type(), t.limit_price(), t.time_in_force());
                 rec.intent = d::OrderIntent::create(rec.intent.header(), rec.intent.intent_id(),
                                                     terms.value())
                                  .value();
             });
         },
         RError::DECISION_MISMATCH, o.decision_records[0]},
        {"m03 input record removed", [&](Entries& e) { e.erase(e.begin() + in(5)); },
         RError::UNPAIRED_RECORD, o.decision_records[5] - 1u},
        {"m04 decision record removed", [&](Entries& e) { e.erase(e.begin() + dec(5)); },
         RError::UNPAIRED_RECORD, o.input_records[6] - 1u},
        {"m05 input and decision swapped",
         [&](Entries& e) { std::swap(at(e, in(5)), at(e, dec(5))); }, RError::UNPAIRED_RECORD,
         o.input_records[5]},
        {"m06 record time moved backward",
         [&](Entries& e) {
             at(e, in(7)).timestamp =
                 d::Timestamp{at(e, in(7) - 1).timestamp.nanoseconds_since_epoch() - 1};
         },
         RError::CLOCK_REGRESSION, o.input_records[7]},
        {"m07 approved input's trading state PAPER -> REPLAY",
         [&](Entries& e) {
             edit_input(at(e, in(0)), [](a::RiskEvaluationInputRecord& rec) {
                 rec.trading_state = State::REPLAY;
             });
         },
         RError::DECISION_MISMATCH, o.decision_records[0]},
        {"m08 approval's client order ID altered",
         [&](Entries& e) {
             Bytes& p = at(e, dec(1)).payload;
             put_u64_at(p, p.size() - 8u, 9'999);
         },
         RError::DECISION_MISMATCH, o.decision_records[1]},
        {"m09 activation record removed", [&](Entries& e) { e.erase(e.begin() + 1); },
         RError::CONFIG_NOT_ACTIVATED, o.input_records[0] - 1u},
        {"m10 second activation appended",
         [&](Entries& e) {
             a::JournalEntry again = e[1];
             again.timestamp = at(e, dec(2)).timestamp;
             e.insert(e.begin() + dec(2) + 1, again);
         },
         RError::UNSUPPORTED_RECORD, o.decision_records[2] + 1u},
        {"m11 decision downgraded to format version 1",
         [&](Entries& e) {
             Bytes& p = at(e, dec(6)).payload;
             p.resize(p.size() - 9u);
             p[0] = 1;
         },
         RError::UNSUPPORTED_RECORD, o.decision_records[6]},
        {"m12 decision from a second RMS producer",
         [&](Entries& e) {
             put_u64_at(at(e, dec(3)).payload, 9, 78);
             at(e, dec(3)).producer = d::ProducerId{78};
         },
         RError::UNSUPPORTED_RECORD, o.decision_records[3]},
        {"m13 input with an undefined execution health",
         [&](Entries& e) {
             edit_input(at(e, in(0)),
                        [](a::RiskEvaluationInputRecord& rec) { rec.execution_health = 7; });
         },
         RError::MALFORMED_PAYLOAD, o.input_records[0]},
        {"m14 decision's intent ID altered",
         [&](Entries& e) { put_u64_at(at(e, dec(2)).payload, 41, 999); }, RError::UNPAIRED_RECORD,
         o.decision_records[2]},
        {"m15 kill switch set on an approved input",
         [&](Entries& e) {
             edit_input(at(e, in(1)),
                        [](a::RiskEvaluationInputRecord& rec) { rec.kill_switch_active = true; });
         },
         RError::DECISION_MISMATCH, o.decision_records[1]},
        {"m16 decision record time +1 ns",
         [&](Entries& e) {
             at(e, dec(6)).timestamp =
                 d::Timestamp{at(e, dec(6)).timestamp.nanoseconds_since_epoch() + 1};
         },
         RError::DECISION_MISMATCH, o.decision_records[6]},
        {"m17 input payload truncated", [&](Entries& e) { at(e, in(3)).payload.pop_back(); },
         RError::MALFORMED_PAYLOAD, o.input_records[3]},
        {"m18 lifecycle stage undefined", [&](Entries& e) { e[1].payload[1] = 7; },
         RError::MALFORMED_PAYLOAD, std::uint64_t{2}},
        {"m19 input appended without a decision",
         [&](Entries& e) {
             a::JournalEntry extra = at(e, in(0));
             extra.timestamp = e.back().timestamp;
             e.push_back(extra);
         },
         RError::UNPAIRED_RECORD, o.journal.head().record_count + 1u},
        {"m20 first input moved before the activation",
         [&](Entries& e) {
             a::JournalEntry moved = at(e, in(0));
             moved.timestamp = e[0].timestamp;
             e.erase(e.begin() + in(0));
             e.insert(e.begin(), moved);
         },
         RError::CONFIG_NOT_ACTIVATED, std::uint64_t{1}},
        {"m21 duplicate-intent rejection's secondary codes dropped",
         [&](Entries& e) {
             Bytes& p = at(e, dec(4)).payload;
             const std::size_t count = p[52];
             p.erase(p.begin() + 53, p.begin() + 53 + static_cast<std::ptrdiff_t>(count));
             p[52] = 0;
         },
         RError::DECISION_MISMATCH, o.decision_records[4]},
        {"m22 input downgraded to format version 1 (no epoch)",
         [&](Entries& e) {
             Bytes& p = at(e, in(1)).payload;
             p.resize(p.size() - 8u);
             p[0] = 1;
         },
         RError::UNSUPPORTED_RECORD, o.input_records[1]},
        {"m23 kill-switch epoch zeroed on an approved input",
         [&](Entries& e) {
             edit_input(at(e, in(1)), [](a::RiskEvaluationInputRecord& rec) {
                 rec.kill_switch_epoch = d::KillSwitchEpoch{0};
             });
         },
         RError::DECISION_MISMATCH, o.decision_records[1]},
    };

    for (const Mutation& m : table) {
        auto entries = base;
        m.edit(entries);
        expect_failure(replay_entries(entries), m.expected, m.name, m.record);
    }
    check(table.size() >= 6u, "at least six negative controls");
    check(o.results[4].decision && o.results[4].decision->secondary_codes().size() == 1u,
          "m21 target has one secondary code (RMS_ORDER_RATE)");

    // Control of the controls: the unedited entries, re-sealed, replay cleanly.
    const auto clean = replay_entries(base);
    check(clean.has_value(), "unedited re-sealed entries replay cleanly: " + describe(clean));
}

// ---------------------------------------------------------------------------
// Randomized property: every generated journal replays identically
// ---------------------------------------------------------------------------

std::vector<Step> random_steps(std::uint64_t seed, std::size_t count)
{
    SplitMix rng{seed};
    std::vector<Step> steps;
    steps.push_back(Step{});  // A plain approval first.
    constexpr std::array<State, 9> states{State::PAPER,  State::PAPER,  State::PAPER,
                                          State::PAPER,  State::PAPER,  State::PAPER,
                                          State::SHADOW, State::HALTED, State::REPLAY};
    constexpr std::array<std::string_view, 5> limits{"100", "99.5", "101", "102.5", "150"};
    for (std::size_t i = 1; i < count; ++i) {
        Step s;
        s.intent = 1u + rng.below(count / 2u);
        s.state = states[rng.below(states.size())];
        s.advance_ms = static_cast<std::int64_t>(rng.below(400));
        s.decide_delay_ns = rng.below(2) == 0 ? 0 : static_cast<std::int64_t>(rng.below(1'000'000));
        s.side = rng.below(2) == 0 ? d::Side::BUY : d::Side::SELL;
        s.quantity = static_cast<std::int64_t>(1u + rng.below(40));
        s.market_order = rng.below(4) == 0;
        s.limit = limits[rng.below(limits.size())];
        s.kill = rng.below(15) == 0;
        s.health = static_cast<std::uint8_t>(rng.below(12) == 0 ? 1u + rng.below(2) : 0u);
        s.time = rng.below(15) == 0 ? d::TimeHealth::BACKWARD_JUMP : d::TimeHealth::RELIABLE;
        s.live_next = rng.below(10) == 0;
        if (rng.below(4) == 0) {
            s.live = {9'000u + rng.below(20)};
        }
        s.margin = rng.below(10) != 0;
        s.alerts_before = rng.below(5) == 0 ? 1 : 0;
        s.market_age_ms = static_cast<std::int64_t>(rng.below(2'000));
        s.unresolved = rng.below(20) == 0 ? 1u : 0u;
        s.epoch = rng.below(25) == 0 ? 0u : 1u + rng.below(3);
        steps.push_back(std::move(s));
    }
    return steps;
}

void test_randomized()
{
    constexpr std::array<std::uint64_t, 4> seeds{0x5EED0022u, 0x0DDBA11u, 0xC0FFEEu, 0x22u};
    std::uint64_t evaluations = 0;
    std::uint64_t approvals = 0;
    std::size_t identical = 0;
    for (const std::uint64_t seed : seeds) {
        const auto steps = random_steps(seed, 150);
        const auto o = run_original(steps);
        const auto first = replay(o->journal, o->journal.head(), config_text());
        const auto repeat = replay(o->journal, o->journal.head(), config_text());
        const bool ok =
            o->ok && first.has_value() && repeat.has_value() && first.value() == repeat.value() &&
            first.value().evaluations == steps.size() &&
            first.value().recorded_decisions_digest == decisions_digest(records_of(*o)) &&
            first.value().replayed_decisions_digest == first.value().recorded_decisions_digest;
        check(ok,
              "seed " + std::to_string(seed) + ": replays bit-for-bit, twice: " + describe(first));
        identical += ok ? 1u : 0u;
        if (first.has_value()) {
            evaluations += first.value().evaluations;
            approvals += first.value().approvals;
        }
    }
    check(identical == seeds.size(), "every seed replays identically");
    check(approvals > 0u && approvals < evaluations, "random runs mix approvals and rejections");
    std::printf("replay_test: randomized %llu evaluations, %llu approvals over %zu seeds\n",
                static_cast<unsigned long long>(evaluations),
                static_cast<unsigned long long>(approvals), seeds.size());
}

// ---------------------------------------------------------------------------
// Source scans
// ---------------------------------------------------------------------------

constexpr std::array<std::string_view, 40> banned_tokens{
    // Ambient time.
    "system_clock",
    "steady_clock",
    "high_resolution_clock",
    "utc_clock",
    "tai_clock",
    "gps_clock",
    "file_clock",
    "<chrono>",
    "<ctime>",
    "<time.h>",
    "std::time(",
    "timespec_get",
    "gettimeofday",
    "clock_gettime",
    "GetSystemTime",
    "GetTickCount",
    "QueryPerformanceCounter",
    // I/O and environment.
    "<windows.h>",
    "<fstream>",
    "<iostream>",
    "<cstdio>",
    "<stdio.h>",
    "<filesystem>",
    "<io.h>",
    "<unistd.h>",
    "fopen",
    "CreateFile",
    "WriteFile",
    "ReadFile",
    "getenv",
    "printf",
    "std::cout",
    // Randomness.
    "<random>",
    "rand(",
    "random_device",
    "mt19937",
    // Adapters, strategy, execution.
    "trading_platform/adapters",
    "trading_platform/strategy",
    "trading_platform/execution",
    "SystemClock",
};

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::vector<std::string> banned_tokens_in(const std::string& text)
{
    std::vector<std::string> found;
    for (const std::string_view token : banned_tokens) {
        if (text.find(token) != std::string::npos) {
            found.emplace_back(token);
        }
    }
    return found;
}

void test_source_scan(const std::filesystem::path& root)
{
    int scanned = 0;
    for (const auto& dir :
         {root / "include" / "trading_platform" / "replay", root / "src" / "replay"}) {
        std::error_code ec;
        check(std::filesystem::is_directory(dir, ec), "replay directory exists: " + dir.string());
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            ++scanned;
            const std::string text = read_text(it->path());
            for (const std::string& token : banned_tokens_in(text)) {
                check(false, "banned token '" + token + "' in " + it->path().string());
            }
            // Requests are only received from RMS here, never issued.
            for (const std::string_view token :
                 {"ExecutionRequestIssuer", "ExecutionIssuanceKey", "::issue("}) {
                check(text.find(token) == std::string::npos, "no request issuance token '" +
                                                                 std::string{token} + "' in " +
                                                                 it->path().string());
            }
            // Includes: the standard library and trading_platform/{domain,
            // audit, rms, replay} only.
            std::istringstream lines{text};
            std::string line;
            while (std::getline(lines, line)) {
                if (line.rfind("#include <trading_platform/", 0) == 0) {
                    const bool allowed = line.rfind("#include <trading_platform/domain/", 0) == 0 ||
                                         line.rfind("#include <trading_platform/audit/", 0) == 0 ||
                                         line.rfind("#include <trading_platform/rms/", 0) == 0 ||
                                         line.rfind("#include <trading_platform/replay/", 0) == 0;
                    check(allowed, "allowed include in " + it->path().string() + ": " + line);
                } else if (line.rfind("#include \"", 0) == 0) {
                    check(false, "no quoted include in " + it->path().string() + ": " + line);
                }
            }
        }
        check(!ec, "replay directory scanned without error");
    }
    check(scanned == 2, "replay header and source scanned");

    // The public header exposes no request type: recomputed requests never
    // leave the harness.
    const std::string header =
        read_text(root / "include" / "trading_platform" / "replay" / "replay_engine.hpp");
    check(header.find("ExecutionRequest") == std::string::npos,
          "replay header names no ExecutionRequest");

    // Positive controls: the scan finds file I/O and the wall clock.
    check(!banned_tokens_in(read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp"))
               .empty(),
          "scan detects file I/O in the file adapter (positive control)");
    check(!banned_tokens_in(
               read_text(root / "include" / "trading_platform" / "adapters" / "system_clock.hpp"))
               .empty(),
          "scan detects the wall-clock adapter (positive control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: replay_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    const std::vector<Step> steps = main_steps();
    const auto original = run_original(steps);
    check(original->ok, "original run completed");
    check(original->results.size() == steps.size() &&
              original->decision_records.size() == steps.size(),
          "one decision per step");

    test_decision_codec(*original);
    test_input_codec(*original);
    test_lifecycle_codec(*original);
    test_replay_reproduces(*original);
    test_determinism(steps, *original);
    test_tamper_detection(*original);
    test_head_anchor(*original);
    test_config_binding(*original);
    test_clock(*original);
    test_monotonic_time(*original);
    test_state_reconstruction(steps, *original);
    test_preconditions(*original);
    test_negative_controls(*original);
    test_randomized();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("replay_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
