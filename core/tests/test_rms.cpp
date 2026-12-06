// Unit and property tests for the RMS core (TPLAT-020): the 22 rejection codes
// of rejection-taxonomy.md, the 19 invariants of rms-invariants.md (document
// numbering), the section 3 check order, journal-before-release, the passkey,
// and source scans. Self-contained and offline; no external test framework.
//
// Usage: rms_test <repository root>
// The repository root is used to read the two risk documents and to scan the
// sources; the test writes no files. Checks are runtime code and are
// unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/memory_journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/rms/issuer.hpp>
#include <trading_platform/rms/risk_config.hpp>
#include <trading_platform/rms/risk_engine.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace a = trading_platform::audit;
namespace d = trading_platform::domain;
namespace r = trading_platform::rms;

namespace {

using Code = d::RejectionCode;
using State = d::ReachableTradingState;
using Status = r::EvaluationStatus;

// ---------------------------------------------------------------------------
// Minimal test harness
// ---------------------------------------------------------------------------

int g_failures = 0;
int g_checks = 0;
std::array<bool, 22> g_primary_seen{};      // Codes emitted as a primary code.
std::array<bool, 20> g_invariant_tested{};  // Index 1..19.

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
    }
}

void covers(int invariant) { g_invariant_tested[static_cast<std::size_t>(invariant)] = true; }

std::string str(std::string_view a, std::string_view b)
{
    std::string s{a};
    s += ": ";
    s += b;
    return s;
}

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

constexpr bool check_order_is_permutation()
{
    std::array<bool, 22> seen{};
    for (const Code code : r::check_order) {
        const auto i = static_cast<std::size_t>(code);
        if (i >= seen.size() || seen[i]) {
            return false;
        }
        seen[i] = true;
    }
    int stage = 1;
    for (const Code code : r::check_order) {
        const int s = r::check_stage(code);
        if (s < stage || s > 6) {
            return false;
        }
        stage = s;
    }
    return r::check_stage(r::check_order.front()) == 1 &&
           r::check_stage(r::check_order.back()) == 6;
}
static_assert(check_order_is_permutation());
static_assert(r::check_stage(static_cast<Code>(22)) == 0);

// INV-01: nothing outside RMS can obtain the key or a request.
template <typename I>
concept can_issue_through = requires(d::ContractHeader h, d::OrderId o, const d::RiskDecision& dec,
                                     d::Timestamp t) { I::issue(h, o, dec, t); };
struct PublicIssuerControl {
    static int issue(d::ContractHeader, d::OrderId, const d::RiskDecision&, d::Timestamp)
    {
        return 0;
    }
};
static_assert(can_issue_through<PublicIssuerControl>);  // Positive control.
static_assert(!can_issue_through<r::ExecutionRequestIssuer>);
static_assert(!std::is_default_constructible_v<r::ExecutionRequestIssuer>);
static_assert(!std::is_default_constructible_v<d::ExecutionIssuanceKey>);
static_assert(!std::is_copy_constructible_v<d::ExecutionIssuanceKey>);

template <typename T>
concept can_issue_with_empty_key =
    requires(d::ContractHeader h, d::OrderId o, const d::RiskDecision& dec, d::Timestamp t) {
        T::issue({}, h, o, dec, t);
    };
static_assert(!can_issue_with_empty_key<d::ExecutionRequest>);
static_assert(!std::is_default_constructible_v<d::ExecutionRequest>);

// INV-19: the engine cannot be reconfigured after construction.
static_assert(!std::is_copy_assignable_v<r::RiskEngine>);
static_assert(!std::is_move_assignable_v<r::RiskEngine>);
static_assert(!std::is_copy_constructible_v<r::RiskEngine>);
static_assert(
    std::is_same_v<decltype(std::declval<const r::RiskEngine&>().config()), const r::RiskConfig&>);
static_assert(noexcept(std::declval<r::RiskEngine&>().evaluate_order(
    std::declval<const r::RiskInputs&>(), State::PAPER)));

// Journaled numeric values never move.
static_assert(static_cast<int>(Status::APPROVED) == 0);
static_assert(static_cast<int>(Status::INTERNAL_FAILURE) == 3);
static_assert(static_cast<int>(r::LossBreachPolicy::REDUCE_ONLY) == 1);
static_assert(a::risk_decision_format_version == 2);
static_assert(r::risk_config_schema_version == 1);

// ---------------------------------------------------------------------------
// Test data (synthetic placeholders only; no real limits)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_time = 1'700'000'000'000'000'000;
constexpr std::int64_t second = 1'000'000'000;

d::Price px(std::string_view text) { return *d::Price::parse(text); }
d::Money money(std::string_view text) { return *d::Money::parse(text); }

d::ContractHeader header(std::uint64_t n)
{
    return d::ContractHeader::create(d::ContractId{n}, d::ProducerId{900}, d::SequenceNumber{n},
                                     d::Timestamp{base_time})
        .value();
}

r::RiskConfig valid_config()
{
    r::RiskConfig c;
    c.version = d::ConfigVersion::create("RISK-TEST-1");
    c.schema_version = r::risk_config_schema_version;
    c.mode = State::PAPER;
    c.effective_from = d::Timestamp{base_time - 3'600 * second};
    c.change_record_id = r::ChangeRecordId::create("CR-TEST-1");
    c.allowed_modes = std::vector<State>{State::PAPER, State::SHADOW};
    c.allowed_instruments =
        std::vector<d::InstrumentId>{d::InstrumentId{101}, d::InstrumentId{102}};
    c.allowed_strategies = std::vector<d::StrategyId>{d::StrategyId{5}};
    c.allowed_order_types = std::vector<d::OrderType>{d::OrderType::LIMIT, d::OrderType::MARKET};
    c.max_market_data_age = d::Duration{second};
    c.max_price_deviation_bps = 500u;
    c.min_order_quantity = d::Quantity{1};
    c.max_order_quantity = d::Quantity{1000};
    c.lot_size = d::Quantity{1};
    c.max_order_notional = money("50000");
    c.max_open_orders = 10u;
    c.max_orders_per_window = 3u;
    c.order_rate_window = d::Duration{second};
    c.max_position = d::Quantity{500};
    c.max_gross_exposure = money("200000");
    c.max_net_exposure = money("100000");
    c.max_daily_loss = money("10000");
    c.max_drawdown = money("20000");
    c.loss_breach_policy = r::LossBreachPolicy::REDUCE_ONLY;
    c.min_margin_buffer = money("100");
    c.decision_ttl = d::Duration{5 * second};
    c.checksum = r::compute_config_checksum(c);
    return c;
}

// Recomputes the checksum after an edit (a correctly re-approved config).
r::RiskConfig resealed(r::RiskConfig c)
{
    c.checksum = r::compute_config_checksum(c);
    return c;
}

d::ConfigRecord record_of(const r::RiskConfig& c)
{
    return d::ConfigRecord{*c.version, *c.checksum};
}

r::EngineIdentity identity()
{
    return r::EngineIdentity{d::ProducerId{77}, d::ContractId{1'000}, d::SequenceNumber{1},
                             d::RiskDecisionId{5'000}, d::OrderId{9'000}};
}

// Journal, clock, and engine, built in place (the engine keeps references).
struct Env {
    explicit Env(r::RiskConfig config, std::optional<d::ConfigRecord> approved = std::nullopt,
                 r::EngineIdentity id = identity())
        : clock{d::Timestamp{base_time}},
          engine{journal, clock, config, approved.value_or(record_of(valid_config())), id}
    {
    }

    a::MemoryJournal journal;
    d::ManualClock clock;
    r::RiskEngine engine;

    void advance(std::int64_t ns) { check(clock.advance(d::Duration{ns}), "clock advanced"); }
};

// Every field of the RiskInputs view, as owned values. The defaults pass
// every check with valid_config().
struct Scenario {
    std::uint64_t intent_id = 1;
    d::InstrumentId instrument{101};
    d::StrategyId strategy{5};
    d::Side side = d::Side::BUY;
    d::OrderType type = d::OrderType::LIMIT;
    std::int64_t quantity = 10;
    std::optional<d::Price> limit = px("100");
    d::InstrumentId market_instrument{101};
    std::optional<d::Price> market_price = px("100");
    d::MarketValidity validity{true, true, true};
    std::optional<d::Timestamp> market_as_of;  // Default: the clock's time.
    d::Duration market_age{0};
    d::InstrumentId position_instrument{101};
    std::int64_t net_position = 0;
    std::int64_t working_buy = 0;
    std::int64_t working_sell = 0;
    std::uint32_t open_orders = 0;
    std::uint32_t unresolved = 0;
    std::vector<d::OrderId> live_ids;
    d::Money gross = money("0");
    d::Money net_exposure = money("0");
    d::Money daily_loss = money("0");
    d::Money drawdown = money("0");
    std::optional<r::MarginView> margin = r::MarginView{money("1000000"), money("1000")};
    bool kill = false;
    std::uint64_t epoch = 1;  // Kill-switch latch epoch (TPLAT-052).
    r::ExecutionHealth health = r::ExecutionHealth::HEALTHY;
    d::TimeHealth time = d::TimeHealth::RELIABLE;
    State state = State::PAPER;

    Scenario& market_order()
    {
        type = d::OrderType::MARKET;
        limit.reset();
        return *this;
    }
};

// Builds the contracts and evaluates. Each call uses the next intent ID unless
// the scenario's ID is reused on purpose.
r::RiskEvaluationResult run(Env& env, const Scenario& s)
{
    const d::Timestamp now = env.clock.peek();
    const auto terms =
        d::OrderTerms::create(s.instrument, s.strategy, s.side, d::Quantity{s.quantity}, s.type,
                              s.limit, d::TimeInForce::DAY);
    check(terms.has_value(), "scenario order terms are valid");
    const auto intent =
        d::OrderIntent::create(header(s.intent_id), d::IntentId{s.intent_id}, terms.value());
    const auto market =
        d::MarketState::create(header(2), s.market_instrument, s.market_price,
                               s.market_as_of.value_or(now), s.market_age, s.validity);
    check(market.has_value(), "scenario market state is valid");
    const auto position =
        d::PositionSnapshot::create(header(3), s.position_instrument, d::PositionSource::INTERNAL,
                                    d::Quantity{s.net_position}, 0u, money("0"), money("0"), now);
    const r::RiskInputs inputs{
        .intent = intent.value(),
        .market = market.value(),
        .position = position.value(),
        .working_buy_quantity = d::Quantity{s.working_buy},
        .working_sell_quantity = d::Quantity{s.working_sell},
        .open_order_count = s.open_orders,
        .unresolved_order_count = s.unresolved,
        .live_client_order_ids = std::span<const d::OrderId>{s.live_ids},
        .gross_exposure = s.gross,
        .net_exposure = s.net_exposure,
        .daily_loss = s.daily_loss,
        .drawdown = s.drawdown,
        .margin = s.margin,
        .kill_switch_active = s.kill,
        .kill_switch_epoch = d::KillSwitchEpoch{s.epoch},
        .execution_health = s.health,
        .time_health = s.time,
    };
    return env.engine.evaluate_order(inputs, s.state);
}

std::vector<Code> codes_of(const r::RiskEvaluationResult& res)
{
    std::vector<Code> codes;
    if (res.decision && res.decision->primary_code()) {
        codes.push_back(*res.decision->primary_code());
        const auto& rest = res.decision->secondary_codes();
        codes.insert(codes.end(), rest.begin(), rest.end());
    }
    return codes;
}

bool has_code(const r::RiskEvaluationResult& res, Code code)
{
    const auto codes = codes_of(res);
    return std::find(codes.begin(), codes.end(), code) != codes.end();
}

std::size_t rank(Code code)
{
    return static_cast<std::size_t>(std::find(r::check_order.begin(), r::check_order.end(), code) -
                                    r::check_order.begin());
}

bool in_check_order(const std::vector<Code>& codes)
{
    for (std::size_t i = 1; i < codes.size(); ++i) {
        if (!(rank(codes[i - 1]) < rank(codes[i]))) {
            return false;
        }
    }
    return true;
}

void expect_approved(const r::RiskEvaluationResult& res, std::string_view what)
{
    check(res.status == Status::APPROVED, str(what, "approved"));
    check(res.decision && res.decision->is_approved() && codes_of(res).empty(),
          str(what, "approved decision has no codes"));
    check(res.request.has_value() && res.journaled, str(what, "journaled and request issued"));
    check(!res.fail_closed && !res.journal_failure, str(what, "no fail-closed signal"));
}

// A journaled rejection whose primary code is `primary`.
void expect_rejected(const r::RiskEvaluationResult& res, Code primary, std::string_view what)
{
    const bool is_primary =
        res.decision && !res.decision->is_approved() && res.decision->primary_code() == primary;
    check(res.status == Status::REJECTED, str(what, "rejected"));
    check(is_primary, str(what, std::string{"primary code "} + std::string{d::to_string(primary)}));
    check(!res.request && res.journaled, str(what, "journaled, no request"));
    check(in_check_order(codes_of(res)), str(what, "codes in check order"));
    if (is_primary && res.status == Status::REJECTED) {
        g_primary_seen[static_cast<std::size_t>(primary)] = true;
    }
}

// ---------------------------------------------------------------------------
// Payload decoding (independent of the encoder)
// ---------------------------------------------------------------------------

struct Reader {
    std::span<const std::uint8_t> bytes;
    std::size_t pos = 0;
    bool ok = true;

    std::uint64_t u(std::size_t width)
    {
        if (pos + width > bytes.size()) {
            ok = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < width; ++i) {
            v |= std::uint64_t{bytes[pos + i]} << (8u * i);
        }
        pos += width;
        return v;
    }
    std::uint8_t u8() { return static_cast<std::uint8_t>(u(1)); }
    std::int64_t i64() { return static_cast<std::int64_t>(u(8)); }
};

// Checks every field of a RISK_DECISION payload (format version 2) against
// the decision and the client order ID of its request (approvals only).
bool payload_matches(std::span<const std::uint8_t> payload, const d::RiskDecision& dec,
                     std::optional<d::OrderId> client_order_id)
{
    Reader in{payload};
    bool ok = in.u8() == a::risk_decision_format_version;
    ok = in.u(8) == dec.header().id().value() && ok;
    ok = in.u(8) == dec.header().producer().value() && ok;
    ok = in.u(8) == dec.header().sequence().value() && ok;
    ok = in.i64() == dec.header().produced_at().nanoseconds_since_epoch() && ok;
    ok = in.u(8) == dec.decision_id().value() && ok;
    ok = in.u(8) == dec.intent_id().value() && ok;
    ok = in.u8() == static_cast<std::uint8_t>(dec.type()) && ok;
    const bool has_primary = in.u8() == 1;
    const std::uint8_t primary = in.u8();
    ok = has_primary == dec.primary_code().has_value() && ok;
    ok = (has_primary ? primary == static_cast<std::uint8_t>(*dec.primary_code()) : primary == 0) &&
         ok;
    const std::size_t count = in.u8();
    ok = count == dec.secondary_codes().size() && ok;
    for (std::size_t i = 0; i < count && ok; ++i) {
        ok = in.u8() == static_cast<std::uint8_t>(dec.secondary_codes()[i]);
    }
    const bool has_config = in.u8() == 1;
    ok = has_config == dec.config().has_value() && ok;
    if (has_config && ok) {
        const std::string_view version = dec.config()->version.view();
        ok = in.u8() == version.size();
        for (std::size_t i = 0; i < version.size() && ok; ++i) {
            ok = in.u8() == static_cast<std::uint8_t>(version[i]);
        }
        for (std::size_t i = 0; i < d::Sha256Digest::size && ok; ++i) {
            ok = in.u8() == dec.config()->checksum.bytes()[i];
        }
    }
    ok = in.i64() == dec.decided_at().nanoseconds_since_epoch() && ok;
    ok = in.i64() == dec.expires_at().nanoseconds_since_epoch() && ok;
    const d::OrderTerms& t = dec.terms();
    ok = in.u(8) == t.instrument().value() && ok;
    ok = in.u(8) == t.strategy().value() && ok;
    ok = in.u8() == static_cast<std::uint8_t>(t.side()) && ok;
    ok = in.i64() == t.quantity().value() && ok;
    ok = in.u8() == static_cast<std::uint8_t>(t.type()) && ok;
    ok = in.u8() == (t.limit_price() ? 1 : 0) && ok;
    ok = in.i64() == (t.limit_price() ? t.limit_price()->units() : 0) && ok;
    ok = in.u8() == static_cast<std::uint8_t>(t.time_in_force()) && ok;
    ok = in.u8() == (client_order_id ? 1 : 0) && ok;
    ok = in.u(8) == (client_order_id ? client_order_id->value() : 0u) && ok;
    return ok && in.ok && in.pos == payload.size();
}

// Decision ID and type of a RISK_DECISION payload (offsets from the layout).
std::pair<std::uint64_t, std::uint8_t> decision_id_and_type(const std::vector<std::uint8_t>& p)
{
    Reader in{p};
    in.pos = 1 + 4 * 8;
    const std::uint64_t id = in.u(8);
    in.pos += 8;
    return {id, in.u8()};
}

// ---------------------------------------------------------------------------
// Documents
// ---------------------------------------------------------------------------

std::vector<std::string> read_lines(const std::filesystem::path& path)
{
    std::vector<std::string> lines;
    std::ifstream in(path, std::ios::binary);
    check(static_cast<bool>(in), "open " + path.string());
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }
    return lines;
}

void test_documents(const std::filesystem::path& root)
{
    // rejection-taxonomy.md section 2: the 22 codes, verbatim and in order.
    std::vector<std::string> codes;
    for (const auto& line : read_lines(root / "docs" / "risk" / "rejection-taxonomy.md")) {
        if (line.rfind("| `RMS_", 0) == 0) {
            const std::size_t end = line.find('`', 3);
            codes.push_back(line.substr(3, end - 3));
        }
    }
    check(codes.size() == 22, "taxonomy lists 22 codes");
    for (std::size_t i = 0; i < codes.size() && i < d::all_rejection_codes.size(); ++i) {
        check(codes[i] == d::to_string(d::all_rejection_codes[i]),
              "taxonomy code " + codes[i] + " matches RejectionCode");
    }

    // rms-invariants.md: INV-01..INV-19 and the six stages of section 3.
    std::vector<std::string> invariants;
    std::vector<std::string> stages;
    bool in_section_3 = false;
    for (const auto& line : read_lines(root / "docs" / "risk" / "rms-invariants.md")) {
        if (line.rfind("| INV-", 0) == 0) {
            invariants.push_back(line.substr(2, 6));
        }
        if (line.rfind("## ", 0) == 0) {
            in_section_3 = line.rfind("## 3.", 0) == 0;
        }
        if (in_section_3 && line.size() > 3 && line[0] >= '1' && line[0] <= '9' && line[1] == '.') {
            stages.push_back(line);
        }
    }
    check(invariants.size() == 19, "rms-invariants lists 19 invariants");
    for (std::size_t i = 0; i < invariants.size(); ++i) {
        char id[8];
        std::snprintf(id, sizeof id, "INV-%02zu", i + 1);
        check(invariants[i] == id, "invariant " + invariants[i] + " numbered in order");
    }
    const std::array<std::string_view, 6> stage_words{"kill switch", "Execution health",
                                                      "Allow-lists", "Market freshness",
                                                      "Order size",  "Position"};
    check(stages.size() == 6, "section 3 has six stages");
    for (std::size_t i = 0; i < stages.size() && i < stage_words.size(); ++i) {
        check(stages[i].find(stage_words[i]) != std::string::npos,
              "section 3 stage " + std::to_string(i + 1) + " is '" + stages[i] + "'");
    }
    if (stages.size() != 6) {
        return;
    }

    // check_order follows the wording of section 3: each code's topic appears
    // in its stage's line, and within a stage in the order written there.
    const std::map<Code, std::string_view> topic{
        {Code::RMS_TRADING_DISABLED, "Trading state"},
        {Code::RMS_KILL_SWITCH, "kill switch"},
        {Code::RMS_AUDIT_UNAVAILABLE, "audit"},
        {Code::RMS_TIME_UNRELIABLE, "time"},
        {Code::RMS_CONFIG_INVALID, "config"},
        {Code::RMS_RECONCILIATION_REQUIRED, "reconciliation"},
        {Code::RMS_EXECUTION_DEGRADED, "Execution health"},
        {Code::RMS_INSTRUMENT_DENIED, "Allow-lists"},
        {Code::RMS_DUPLICATE_INTENT, "duplicates"},
        {Code::RMS_DUPLICATE_ORDER, "duplicates"},
        {Code::RMS_MARKET_STALE, "freshness"},
        {Code::RMS_MARKET_INVALID, "validity"},
        {Code::RMS_PRICE_BAND, "price bounds"},
        {Code::RMS_ORDER_SIZE, "Order size"},
        {Code::RMS_NOTIONAL_LIMIT, "notional"},
        {Code::RMS_OPEN_ORDER_LIMIT, "open orders"},
        {Code::RMS_ORDER_RATE, "rate"},
        {Code::RMS_POSITION_LIMIT, "Position"},
        {Code::RMS_EXPOSURE_LIMIT, "exposure"},
        {Code::RMS_DAILY_LOSS, "loss"},
        {Code::RMS_DRAWDOWN, "drawdown"},
        {Code::RMS_MARGIN, "margin"},
    };
    check(topic.size() == 22, "every code has a section 3 topic");
    int previous_stage = 0;
    std::size_t previous_pos = 0;
    for (const Code code : r::check_order) {
        const int stage = r::check_stage(code);
        const std::string& line = stages[static_cast<std::size_t>(stage - 1)];
        const std::size_t pos = line.find(topic.at(code));
        const std::string name{d::to_string(code)};
        check(pos != std::string::npos, name + " topic is in section 3 stage line");
        check(stage > previous_stage || pos >= previous_pos,
              name + " follows the section 3 order within its stage");
        previous_stage = stage;
        previous_pos = pos;
    }
}

// ---------------------------------------------------------------------------
// Baseline approval, payload, journal before release (INV-01, INV-04, INV-14)
// ---------------------------------------------------------------------------

void test_approval_and_journal()
{
    Env env{valid_config()};
    check(!env.engine.config_error().has_value(), "valid config accepted");
    Scenario s;
    s.intent_id = 11;
    const auto res = run(env, s);
    expect_approved(res, "baseline");
    if (!res.decision || !res.request) {
        return;
    }
    const d::RiskDecision& dec = *res.decision;
    const d::ExecutionRequest& req = *res.request;
    const d::Timestamp now{base_time};

    check(dec.config() == record_of(valid_config()), "INV-04: decision carries version+checksum");
    check(req.config() == *dec.config(), "request carries the same config record");
    check(dec.decided_at() == now && dec.expires_at() == d::Timestamp{base_time + 5 * second},
          "decision time is the clock reading; expiry is decided + ttl");
    check(dec.header().producer() == d::ProducerId{77} &&
              dec.header().id() == d::ContractId{1'000} &&
              dec.header().sequence() == d::SequenceNumber{1} &&
              dec.decision_id() == d::RiskDecisionId{5'000},
          "decision IDs come from the engine identity");
    check(req.decision_id() == dec.decision_id() && req.intent_id() == d::IntentId{11} &&
              req.client_order_id() == d::OrderId{9'000} && req.expires_at() == dec.expires_at(),
          "request links decision, intent, client order ID, expiry");
    check(req.terms() == dec.terms() && req.header().id() == d::ContractId{1'001} &&
              req.header().sequence() == d::SequenceNumber{2},
          "request copies the approved terms; next contract ID and sequence");

    // INV-14: the decision is durable in the journal before the request exists.
    const auto records = env.journal.read_all();
    check(records.has_value() && records.value().size() == 1, "one record journaled");
    if (records.has_value() && records.value().size() == 1) {
        const a::JournalRecord& rec = records.value().front();
        check(rec.type == d::AuditEventType::RISK_DECISION && rec.producer == d::ProducerId{77} &&
                  rec.timestamp == now,
              "record is a RISK_DECISION from the engine at decision time");
        check(payload_matches(rec.payload, dec, req.client_order_id()),
              "payload decodes to the decision and the request's client order ID");
        const auto encoded = a::encode_risk_decision(dec, req.client_order_id());
        check(encoded.has_value() && encoded.value() == rec.payload,
              "payload equals encode_risk_decision");
        const auto entry = a::risk_decision_entry(dec, req.client_order_id());
        check(entry.has_value() && entry.value().type == d::AuditEventType::RISK_DECISION &&
                  entry.value().timestamp == now && entry.value().producer == d::ProducerId{77},
              "risk_decision_entry fields");
    }
    covers(14);
    covers(4);

    // Payload of a rejection with secondary codes, and of a market order.
    Scenario bad;
    bad.intent_id = 12;
    bad.kill = true;
    bad.margin.reset();
    bad.market_order();
    const auto rej = run(env, bad);
    check(rej.decision.has_value() && rej.decision->secondary_codes().size() == 1,
          "rejection with one secondary code");
    const auto all = env.journal.read_all();
    if (rej.decision && all.has_value() && all.value().size() == 2) {
        check(payload_matches(all.value().back().payload, *rej.decision, std::nullopt),
              "rejected market-order payload decodes field by field");
    } else {
        check(false, "two records after the rejection");
    }
    // A decision without a config record (invalid config).
    r::RiskConfig broken = valid_config();
    broken.max_drawdown.reset();
    Env env2{broken};
    const auto invalid = run(env2, Scenario{});
    const auto rec2 = env2.journal.read_all();
    check(invalid.decision && !invalid.decision->config().has_value(),
          "invalid config: no config record");
    check(invalid.decision && rec2.has_value() && rec2.value().size() == 1 &&
              payload_matches(rec2.value().front().payload, *invalid.decision, std::nullopt),
          "payload without config record decodes");
}

// ---------------------------------------------------------------------------
// The 22 rejection codes, one dedicated case each
// ---------------------------------------------------------------------------

void test_trading_disabled()
{
    for (const State state : d::all_reachable_trading_states) {
        Env env{valid_config()};
        Scenario s;
        s.state = state;
        const auto res = run(env, s);
        const std::string what{"state " + std::string{d::to_string(d::to_global(state))}};
        if (state == State::PAPER || state == State::SHADOW) {
            expect_approved(res, what);
            continue;
        }
        expect_rejected(res, Code::RMS_TRADING_DISABLED, what);
        check(has_code(res, Code::RMS_RECONCILIATION_REQUIRED) == (state != State::REPLAY),
              str(what, "reconciliation required except in REPLAY"));
        check(!res.fail_closed, str(what, "no trigger outside PAPER/SHADOW"));
    }
    covers(16);
}

void test_kill_switch()
{
    Env env{valid_config()};
    Scenario s;
    s.kill = true;
    const auto res = run(env, s);
    expect_rejected(res, Code::RMS_KILL_SWITCH, "kill switch");
    check(res.fail_closed == d::FailClosedCause::KILL_SWITCH, "kill switch signals KILL_SWITCH");

    // INV-13: toggle mid-stream; no approval while active.
    Env stream{valid_config()};
    int approvals_while_active = 0;
    int approvals_while_clear = 0;
    for (std::uint64_t i = 1; i <= 12; ++i) {
        Scenario t;
        t.intent_id = i;
        t.kill = i >= 4 && i <= 9;
        stream.advance(second);  // Keep the rate window clear.
        const auto res2 = run(stream, t);
        if (res2.request) {
            (t.kill ? approvals_while_active : approvals_while_clear) += 1;
        }
        if (t.kill) {
            check(res2.decision && res2.decision->primary_code() == Code::RMS_KILL_SWITCH,
                  "INV-13: rejected while the kill switch is active");
        }
    }
    check(approvals_while_active == 0 && approvals_while_clear == 6,
          "INV-13: no approval while active; approvals when clear");

    // TPLAT-052: the latch epoch is copied into the request; an unknown
    // (zero) epoch is an active kill switch.
    for (const std::uint64_t epoch : {std::uint64_t{1}, std::uint64_t{7}, ~std::uint64_t{0}}) {
        Env e{valid_config()};
        Scenario t;
        t.epoch = epoch;
        const auto approved = run(e, t);
        expect_approved(approved, "valid epoch " + std::to_string(epoch));
        check(approved.request &&
                  approved.request->kill_switch_epoch() == d::KillSwitchEpoch{epoch},
              "request carries the epoch RMS evaluated under: " + std::to_string(epoch));
    }
    {
        Env e{valid_config()};
        Scenario t;
        t.epoch = 0;
        const auto zero = run(e, t);
        expect_rejected(zero, Code::RMS_KILL_SWITCH, "zero latch epoch");
        check(!zero.request && zero.fail_closed == d::FailClosedCause::KILL_SWITCH,
              "zero latch epoch: no request; signals KILL_SWITCH");
        Scenario both;
        both.intent_id = 2;
        both.kill = true;
        both.epoch = 0;
        e.advance(second);
        const auto res3 = run(e, both);
        check(res3.decision && res3.decision->primary_code() == Code::RMS_KILL_SWITCH &&
                  res3.decision->secondary_codes().empty(),
              "kill switch active and zero epoch: one RMS_KILL_SWITCH code");
    }
    covers(13);
}

void test_audit_unavailable()
{
    for (const auto fault : {a::MemoryFault::WRITE_FAILED, a::MemoryFault::PARTIAL_WRITE,
                             a::MemoryFault::SYNC_FAILED}) {
        for (const State state : {State::PAPER, State::SHADOW}) {
            Env env{valid_config()};
            env.journal.fail_next_append(fault);
            Scenario s;
            s.state = state;
            const auto res = run(env, s);
            const std::string what = "journal fault " + std::to_string(static_cast<int>(fault));
            check(res.status == Status::AUDIT_UNAVAILABLE, str(what, "status AUDIT_UNAVAILABLE"));
            check(res.decision && res.decision->primary_code() == Code::RMS_AUDIT_UNAVAILABLE &&
                      res.decision->secondary_codes().empty(),
                  str(what, "primary RMS_AUDIT_UNAVAILABLE"));
            check(!res.request && !res.journaled, str(what, "nothing issued, nothing durable"));
            check(res.fail_closed == d::FailClosedCause::JOURNAL_WRITE_FAILURE,
                  str(what, "signals JOURNAL_WRITE_FAILURE"));
            check(res.journal_failure.has_value(), str(what, "journal failure reported"));
            check(res.decision && res.decision->decision_id() == d::RiskDecisionId{5'001},
                  str(what, "unjournaled decision has a new decision ID"));
            if (res.status == Status::AUDIT_UNAVAILABLE && res.decision &&
                res.decision->primary_code() == Code::RMS_AUDIT_UNAVAILABLE) {
                g_primary_seen[static_cast<std::size_t>(Code::RMS_AUDIT_UNAVAILABLE)] = true;
            }

            // Applying the signal halts trading (trading-state-machine.md s3).
            auto machine =
                d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, d::Timestamp{base_time});
            const auto step = [&](const d::TradingInput& input) {
                check(machine.apply(input).outcome == d::TradingTransitionOutcome::APPLIED,
                      "drive trading state");
            };
            const d::Timestamp t{base_time};
            step(d::TradingInput::signal(d::TradingEvent::CONFIG_LOADED, t));
            step(d::TradingInput::signal(d::TradingEvent::SELF_TESTS_PASSED, t));
            step(d::TradingInput::signal(d::TradingEvent::WARMUP_COMPLETE, t));
            step(d::TradingInput::signal(d::TradingEvent::RECONCILIATION_MATCH, t));
            step(d::TradingInput::mode_request(d::TradingEvent::HUMAN_ENABLE, d::OperatorId{1},
                                               d::to_global(state), t));
            check(machine.reachable_state() == state, "machine in the operating mode");
            if (res.fail_closed) {
                step(d::TradingInput::trigger(*res.fail_closed, t));
            }
            check(machine.reachable_state() == State::HALTED, str(what, "trading state HALTED"));

            // The journal stays halted: every later intent is refused too.
            Scenario next;
            next.intent_id = 2;
            const auto later = run(env, next);
            check(later.status == Status::AUDIT_UNAVAILABLE && !later.request &&
                      later.journal_failure &&
                      later.journal_failure->error == a::JournalError::JOURNAL_HALTED,
                  str(what, "later intents refused; journal halted"));
        }
    }
    // A rejection that cannot be journaled keeps its codes and adds audit.
    Env env{valid_config()};
    env.journal.fail_next_append(a::MemoryFault::WRITE_FAILED);
    Scenario s;
    s.margin.reset();
    s.state = State::HALTED;
    const auto res = run(env, s);
    check(res.status == Status::AUDIT_UNAVAILABLE &&
              codes_of(res) ==
                  std::vector<Code>{Code::RMS_TRADING_DISABLED, Code::RMS_AUDIT_UNAVAILABLE,
                                    Code::RMS_RECONCILIATION_REQUIRED, Code::RMS_MARGIN},
          "unjournaled rejection: original codes plus audit, in check order");
    check(res.fail_closed == d::FailClosedCause::JOURNAL_WRITE_FAILURE,
          "journal failure is signalled in any state");
    check(env.journal.bytes().empty(), "nothing written");
    covers(14);
    covers(3);
}

void test_time_unreliable()
{
    for (const auto health : {d::TimeHealth::NO_OBSERVATION, d::TimeHealth::BACKWARD_JUMP,
                              d::TimeHealth::FORWARD_JUMP, d::TimeHealth::INTERVAL_OVERFLOW}) {
        Env env{valid_config()};
        Scenario s;
        s.time = health;
        const auto res = run(env, s);
        expect_rejected(res, Code::RMS_TIME_UNRELIABLE,
                        "time health " + std::string{d::to_string(health)});
        check(res.fail_closed == d::FailClosedCause::TIME_UNRELIABLE, "signals TIME_UNRELIABLE");
    }

    // INV-18: a clock jump seen by the monitor, and a backward reading seen
    // by the engine itself.
    Env env{valid_config()};
    auto monitor = d::TimeReliabilityMonitor::create(d::Duration{second}).value();
    Scenario s;
    s.intent_id = 1;
    s.time = monitor.observe(env.clock);
    expect_approved(run(env, s), "reliable time");
    env.advance(5 * second);  // Jump beyond the monitor's limit.
    s.intent_id = 2;
    s.time = monitor.observe(env.clock);
    check(s.time == d::TimeHealth::FORWARD_JUMP, "monitor latched a forward jump");
    expect_rejected(run(env, s), Code::RMS_TIME_UNRELIABLE, "clock jump fake");

    Env back{valid_config()};
    Scenario ok;
    ok.intent_id = 1;
    back.advance(second);
    expect_approved(run(back, ok), "before backward step");
    back.clock.set_time(d::Timestamp{base_time + second - 1});
    ok.intent_id = 2;
    expect_rejected(run(back, ok), Code::RMS_TIME_UNRELIABLE, "engine sees a backward reading");
    back.clock.set_time(d::Timestamp{base_time + 2 * second});
    ok.intent_id = 3;
    expect_approved(run(back, ok), "forward again");
    covers(18);
}

void test_config_invalid()
{
    // Each missing field.
    using Edit = std::function<void(r::RiskConfig&)>;
    const std::vector<std::pair<std::string_view, Edit>> missing{
        {"version", [](r::RiskConfig& c) { c.version.reset(); }},
        {"checksum", [](r::RiskConfig& c) { c.checksum.reset(); }},
        {"schema_version", [](r::RiskConfig& c) { c.schema_version.reset(); }},
        {"mode", [](r::RiskConfig& c) { c.mode.reset(); }},
        {"effective_from", [](r::RiskConfig& c) { c.effective_from.reset(); }},
        {"change_record_id", [](r::RiskConfig& c) { c.change_record_id.reset(); }},
        {"allowed_modes", [](r::RiskConfig& c) { c.allowed_modes.reset(); }},
        {"allowed_instruments", [](r::RiskConfig& c) { c.allowed_instruments.reset(); }},
        {"allowed_strategies", [](r::RiskConfig& c) { c.allowed_strategies.reset(); }},
        {"allowed_order_types", [](r::RiskConfig& c) { c.allowed_order_types.reset(); }},
        {"max_market_data_age", [](r::RiskConfig& c) { c.max_market_data_age.reset(); }},
        {"max_price_deviation_bps", [](r::RiskConfig& c) { c.max_price_deviation_bps.reset(); }},
        {"min_order_quantity", [](r::RiskConfig& c) { c.min_order_quantity.reset(); }},
        {"max_order_quantity", [](r::RiskConfig& c) { c.max_order_quantity.reset(); }},
        {"lot_size", [](r::RiskConfig& c) { c.lot_size.reset(); }},
        {"max_order_notional", [](r::RiskConfig& c) { c.max_order_notional.reset(); }},
        {"max_open_orders", [](r::RiskConfig& c) { c.max_open_orders.reset(); }},
        {"max_orders_per_window", [](r::RiskConfig& c) { c.max_orders_per_window.reset(); }},
        {"order_rate_window", [](r::RiskConfig& c) { c.order_rate_window.reset(); }},
        {"max_position", [](r::RiskConfig& c) { c.max_position.reset(); }},
        {"max_gross_exposure", [](r::RiskConfig& c) { c.max_gross_exposure.reset(); }},
        {"max_net_exposure", [](r::RiskConfig& c) { c.max_net_exposure.reset(); }},
        {"max_daily_loss", [](r::RiskConfig& c) { c.max_daily_loss.reset(); }},
        {"max_drawdown", [](r::RiskConfig& c) { c.max_drawdown.reset(); }},
        {"loss_breach_policy", [](r::RiskConfig& c) { c.loss_breach_policy.reset(); }},
        {"min_margin_buffer", [](r::RiskConfig& c) { c.min_margin_buffer.reset(); }},
        {"decision_ttl", [](r::RiskConfig& c) { c.decision_ttl.reset(); }},
    };
    check(missing.size() == 27, "every RiskConfig field has a missing-field case");
    for (const auto& [name, edit] : missing) {
        r::RiskConfig c = valid_config();
        edit(c);
        Env env{c};
        check(env.engine.config_error() == r::ConfigError::MISSING_FIELD,
              "missing " + std::string{name} + " is MISSING_FIELD");
        Scenario s;
        s.instrument = d::InstrumentId{999};  // Would be denied with a valid config.
        s.market_instrument = s.instrument;
        s.position_instrument = s.instrument;
        const auto res = run(env, s);
        expect_rejected(res, Code::RMS_CONFIG_INVALID, "missing " + std::string{name});
        check(codes_of(res) == std::vector<Code>{Code::RMS_CONFIG_INVALID},
              "limit checks are skipped without a valid config");
        check(res.fail_closed == d::FailClosedCause::CONFIG_MISMATCH,
              "config invalid signals CONFIG_MISMATCH (disables)");
        check(res.decision && !res.decision->config().has_value(), "no config record recorded");
    }

    // Structural bounds (each resealed, so only the bound fails).
    const std::vector<std::pair<std::string_view, Edit>> out_of_range{
        {"schema version 2", [](r::RiskConfig& c) { c.schema_version = 2u; }},
        {"schema version 0", [](r::RiskConfig& c) { c.schema_version = 0u; }},
        {"config mode HALTED", [](r::RiskConfig& c) { c.mode = State::HALTED; }},
        {"config mode REPLAY", [](r::RiskConfig& c) { c.mode = State::REPLAY; }},
        {"mode HALTED", [](r::RiskConfig& c) { c.allowed_modes->push_back(State::HALTED); }},
        {"instrument 0",
         [](r::RiskConfig& c) { c.allowed_instruments->push_back(d::InstrumentId{0}); }},
        {"strategy 0", [](r::RiskConfig& c) { c.allowed_strategies->push_back(d::StrategyId{0}); }},
        {"order type 7",
         [](r::RiskConfig& c) { c.allowed_order_types->push_back(static_cast<d::OrderType>(7)); }},
        {"negative age", [](r::RiskConfig& c) { c.max_market_data_age = d::Duration{-1}; }},
        {"bps 10001", [](r::RiskConfig& c) { c.max_price_deviation_bps = 10'001u; }},
        {"min qty 0", [](r::RiskConfig& c) { c.min_order_quantity = d::Quantity{0}; }},
        {"max < min", [](r::RiskConfig& c) { c.max_order_quantity = d::Quantity{0}; }},
        {"lot 0", [](r::RiskConfig& c) { c.lot_size = d::Quantity{0}; }},
        {"notional 0", [](r::RiskConfig& c) { c.max_order_notional = money("0"); }},
        {"open orders 0", [](r::RiskConfig& c) { c.max_open_orders = 0u; }},
        {"per window 0", [](r::RiskConfig& c) { c.max_orders_per_window = 0u; }},
        {"window 0", [](r::RiskConfig& c) { c.order_rate_window = d::Duration{0}; }},
        {"position 0", [](r::RiskConfig& c) { c.max_position = d::Quantity{0}; }},
        {"gross 0", [](r::RiskConfig& c) { c.max_gross_exposure = money("0"); }},
        {"net > gross", [](r::RiskConfig& c) { c.max_net_exposure = money("200000.0001"); }},
        {"daily loss 0", [](r::RiskConfig& c) { c.max_daily_loss = money("0"); }},
        {"drawdown 0", [](r::RiskConfig& c) { c.max_drawdown = money("0"); }},
        {"policy 9",
         [](r::RiskConfig& c) { c.loss_breach_policy = static_cast<r::LossBreachPolicy>(9); }},
        {"buffer < 0", [](r::RiskConfig& c) { c.min_margin_buffer = money("-1"); }},
        {"ttl 0", [](r::RiskConfig& c) { c.decision_ttl = d::Duration{0}; }},
    };
    for (const auto& [name, edit] : out_of_range) {
        r::RiskConfig c = valid_config();
        edit(c);
        c = resealed(c);
        Env env{c, record_of(c)};
        check(env.engine.config_error() == r::ConfigError::OUT_OF_RANGE,
              std::string{name} + " is OUT_OF_RANGE");
        expect_rejected(run(env, Scenario{}), Code::RMS_CONFIG_INVALID, name);
    }

    // INV-04: tampered checksum, tampered content, unapproved record.
    {
        r::RiskConfig c = valid_config();
        auto bytes = c.checksum->bytes();
        bytes[0] = static_cast<std::uint8_t>(bytes[0] ^ 1u);
        c.checksum = d::Sha256Digest{bytes};
        Env env{c};
        check(env.engine.config_error() == r::ConfigError::CHECKSUM_MISMATCH,
              "tampered checksum is CHECKSUM_MISMATCH");
        expect_rejected(run(env, Scenario{}), Code::RMS_CONFIG_INVALID, "tampered checksum");
    }
    {
        r::RiskConfig c = valid_config();
        c.max_position = d::Quantity{501};  // Loosened without resealing.
        Env env{c};
        check(env.engine.config_error() == r::ConfigError::CHECKSUM_MISMATCH,
              "content edited after sealing is CHECKSUM_MISMATCH");
    }
    {
        r::RiskConfig c = resealed([] {
            r::RiskConfig x = valid_config();
            x.max_position = d::Quantity{501};
            return x;
        }());
        Env env{c};  // Sealed correctly but not the approved record.
        check(env.engine.config_error() == r::ConfigError::NOT_APPROVED,
              "correctly sealed but unapproved config is NOT_APPROVED");
        expect_rejected(run(env, Scenario{}), Code::RMS_CONFIG_INVALID, "unapproved config");
        Env approved{c, record_of(c)};
        check(!approved.engine.config_error(), "the same config with its approval is accepted");
        expect_approved(run(approved, Scenario{}), "approved re-sealed config");
    }
    {
        r::RiskConfig c = valid_config();
        c.version = d::ConfigVersion::create("RISK-TEST-2");
        c = resealed(c);
        Env env{c, d::ConfigRecord{*d::ConfigVersion::create("RISK-TEST-1"), *c.checksum}};
        check(env.engine.config_error() == r::ConfigError::NOT_APPROVED,
              "version differs from the approved record");
    }
    // The fail-closed signal is only given in an operating mode.
    {
        r::RiskConfig c = valid_config();
        c.lot_size.reset();
        Env env{c};
        Scenario s;
        s.state = State::HALTED;
        const auto res = run(env, s);
        check(has_code(res, Code::RMS_CONFIG_INVALID) && !res.fail_closed,
              "no config trigger outside PAPER/SHADOW");
    }
    covers(4);
}

void test_checksum()
{
    const r::RiskConfig base = valid_config();
    const auto sum = r::compute_config_checksum(base);
    check(sum.has_value() && sum == r::compute_config_checksum(valid_config()),
          "checksum is deterministic");
    r::RiskConfig other = base;
    other.checksum = d::Sha256Digest::zero();
    check(r::compute_config_checksum(other) == sum, "checksum field is not hashed");

    using Edit = std::function<void(r::RiskConfig&)>;
    const std::vector<Edit> edits{
        [](r::RiskConfig& c) { c.version = d::ConfigVersion::create("RISK-TEST-X"); },
        [](r::RiskConfig& c) { c.schema_version = 2u; },
        [](r::RiskConfig& c) { c.mode = State::SHADOW; },
        [](r::RiskConfig& c) { c.effective_from = d::Timestamp{base_time - 3'600 * second + 1}; },
        [](r::RiskConfig& c) { c.change_record_id = r::ChangeRecordId::create("CR-TEST-2"); },
        [](r::RiskConfig& c) { c.allowed_modes->pop_back(); },
        [](r::RiskConfig& c) { c.allowed_instruments->push_back(d::InstrumentId{103}); },
        [](r::RiskConfig& c) { c.allowed_strategies->push_back(d::StrategyId{6}); },
        [](r::RiskConfig& c) { c.allowed_order_types->pop_back(); },
        [](r::RiskConfig& c) { c.max_market_data_age = d::Duration{second + 1}; },
        [](r::RiskConfig& c) { c.max_price_deviation_bps = 501u; },
        [](r::RiskConfig& c) { c.min_order_quantity = d::Quantity{2}; },
        [](r::RiskConfig& c) { c.max_order_quantity = d::Quantity{999}; },
        [](r::RiskConfig& c) { c.lot_size = d::Quantity{2}; },
        [](r::RiskConfig& c) { c.max_order_notional = money("50000.0001"); },
        [](r::RiskConfig& c) { c.max_open_orders = 11u; },
        [](r::RiskConfig& c) { c.max_orders_per_window = 4u; },
        [](r::RiskConfig& c) { c.order_rate_window = d::Duration{second + 1}; },
        [](r::RiskConfig& c) { c.max_position = d::Quantity{499}; },
        [](r::RiskConfig& c) { c.max_gross_exposure = money("200000.0001"); },
        [](r::RiskConfig& c) { c.max_net_exposure = money("99999.9999"); },
        [](r::RiskConfig& c) { c.max_daily_loss = money("10000.0001"); },
        [](r::RiskConfig& c) { c.max_drawdown = money("20000.0001"); },
        [](r::RiskConfig& c) { c.loss_breach_policy = r::LossBreachPolicy::HALT; },
        [](r::RiskConfig& c) { c.min_margin_buffer = money("100.0001"); },
        [](r::RiskConfig& c) { c.decision_ttl = d::Duration{5 * second + 1}; },
        [](r::RiskConfig& c) { c.max_drawdown.reset(); },
    };
    std::set<std::vector<std::uint8_t>> distinct;
    distinct.insert(std::vector<std::uint8_t>(sum->bytes().begin(), sum->bytes().end()));
    for (std::size_t i = 0; i < edits.size(); ++i) {
        r::RiskConfig c = base;
        edits[i](c);
        const auto edited = r::compute_config_checksum(c);
        check(edited.has_value() && edited != sum,
              "edit " + std::to_string(i) + " changes the checksum");
        if (edited) {
            distinct.insert(
                std::vector<std::uint8_t>(edited->bytes().begin(), edited->bytes().end()));
        }
    }
    check(distinct.size() == edits.size() + 1, "every edit gives a different checksum");
}

void test_reconciliation_required()
{
    Env env{valid_config()};
    Scenario s;
    s.unresolved = 1;
    const auto res = run(env, s);
    expect_rejected(res, Code::RMS_RECONCILIATION_REQUIRED, "unresolved order");
    check(!res.fail_closed, "reconciliation rejection does not trigger (taxonomy: Reject)");

    // INV-15: after an ambiguous outcome, zero additional sends until the
    // order is reconciled.
    Env stream{valid_config()};
    Scenario first;
    first.intent_id = 1;
    expect_approved(run(stream, first), "order sent");
    int sends = 0;
    for (std::uint64_t i = 2; i <= 8; ++i) {
        Scenario retry;
        retry.intent_id = i;
        retry.unresolved = 1;  // The sent order timed out: SUBMITTED_UNKNOWN.
        stream.advance(second);
        const auto res2 = run(stream, retry);
        sends += res2.request ? 1 : 0;
        check(res2.decision && res2.decision->primary_code() == Code::RMS_RECONCILIATION_REQUIRED,
              "INV-15: rejected while an order is unresolved");
    }
    check(sends == 0, "INV-15: zero additional sends until reconciliation");
    Scenario after;
    after.intent_id = 9;
    stream.advance(second);
    expect_approved(run(stream, after), "sends resume after reconciliation");
    covers(15);
}

void test_restart_safeguard()
{
    // INV-16: after restart, reject until reconciliation MATCH + human enable.
    for (int restart = 0; restart < 2; ++restart) {
        Env env{valid_config()};
        const d::Timestamp t{base_time};
        auto machine = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, t);
        std::uint64_t id = 1;
        const auto attempt = [&](std::string_view when) {
            Scenario s;
            s.intent_id = id++;
            s.state = machine.reachable_state();
            env.advance(second);
            const auto res = run(env, s);
            check(!res.request && has_code(res, Code::RMS_RECONCILIATION_REQUIRED),
                  str(when, "rejected with RMS_RECONCILIATION_REQUIRED"));
            return res;
        };
        const auto first = attempt("first intent after restart");
        check(machine.reachable_state() == State::BOOT && first.decision &&
                  first.decision->primary_code() == Code::RMS_TRADING_DISABLED,
              "restart: BOOT, primary RMS_TRADING_DISABLED (check order)");
        (void)attempt("BOOT");
        const auto step = [&](const d::TradingInput& input) {
            check(machine.apply(input).outcome == d::TradingTransitionOutcome::APPLIED,
                  "drive trading state");
        };
        step(d::TradingInput::signal(d::TradingEvent::CONFIG_LOADED, t));
        Scenario probe;
        const auto run_in_state = [&](std::string_view when) {
            probe.intent_id = id++;
            probe.state = machine.reachable_state();
            env.advance(second);
            const auto res = run(env, probe);
            check(!res.request && has_code(res, Code::RMS_RECONCILIATION_REQUIRED),
                  str(when, "rejected with RMS_RECONCILIATION_REQUIRED"));
        };
        run_in_state("SELF_TEST");
        step(d::TradingInput::signal(d::TradingEvent::SELF_TESTS_PASSED, t));
        run_in_state("DATA_WARMUP");
        step(d::TradingInput::signal(d::TradingEvent::WARMUP_COMPLETE, t));
        run_in_state("RECONCILING");
        step(d::TradingInput::signal(d::TradingEvent::RECONCILIATION_MATCH, t));
        run_in_state("RECONCILING after MATCH, before human enable");
        step(d::TradingInput::mode_request(d::TradingEvent::HUMAN_ENABLE, d::OperatorId{1},
                                           d::GlobalTradingState::PAPER, t));
        probe.intent_id = id++;
        probe.state = machine.reachable_state();
        env.advance(second);
        expect_approved(run(env, probe), "after MATCH and human enable");
    }
    covers(16);
}

void test_execution_degraded()
{
    for (const auto health : {r::ExecutionHealth::DEGRADED, r::ExecutionHealth::DISCONNECTED,
                              static_cast<r::ExecutionHealth>(9)}) {
        Env env{valid_config()};
        Scenario s;
        s.health = health;
        const auto res = run(env, s);
        expect_rejected(res, Code::RMS_EXECUTION_DEGRADED,
                        "execution " + std::string{r::to_string(health)});
        check(res.fail_closed == d::FailClosedCause::EXECUTION_DISCONNECT,
              "signals EXECUTION_DISCONNECT");
    }
    covers(17);
}

void test_instrument_denied()
{
    {
        Env env{valid_config()};
        Scenario s;
        s.instrument = d::InstrumentId{103};
        s.market_instrument = s.instrument;
        s.position_instrument = s.instrument;
        expect_rejected(run(env, s), Code::RMS_INSTRUMENT_DENIED, "unknown instrument");
        s.intent_id = 2;
        s.instrument = d::InstrumentId{102};  // Allow-listed.
        s.market_instrument = s.instrument;
        s.position_instrument = s.instrument;
        expect_approved(run(env, s), "allow-listed second instrument");
    }
    {
        Env env{valid_config()};
        Scenario s;
        s.strategy = d::StrategyId{6};
        expect_rejected(run(env, s), Code::RMS_INSTRUMENT_DENIED, "unknown strategy");
    }
    {
        r::RiskConfig c = valid_config();
        c.allowed_order_types = std::vector<d::OrderType>{d::OrderType::LIMIT};
        c = resealed(c);
        Env env{c, record_of(c)};
        Scenario s;
        s.market_order();
        expect_rejected(run(env, s), Code::RMS_INSTRUMENT_DENIED,
                        "INV-07: market order not allowed by policy");
        Env allowed{valid_config()};
        expect_approved(run(allowed, s), "market order allowed by policy");
    }
    {
        r::RiskConfig c = valid_config();
        c.allowed_modes = std::vector<State>{State::PAPER};
        c = resealed(c);
        Env env{c, record_of(c)};
        Scenario s;
        s.state = State::SHADOW;
        expect_rejected(run(env, s), Code::RMS_INSTRUMENT_DENIED, "mode not allow-listed");
    }
    // Empty lists deny everything.
    using Edit = std::function<void(r::RiskConfig&)>;
    for (const Edit& edit : std::vector<Edit>{
             [](r::RiskConfig& c) { c.allowed_modes->clear(); },
             [](r::RiskConfig& c) { c.allowed_instruments->clear(); },
             [](r::RiskConfig& c) { c.allowed_strategies->clear(); },
             [](r::RiskConfig& c) { c.allowed_order_types->clear(); },
         }) {
        r::RiskConfig c = valid_config();
        edit(c);
        c = resealed(c);
        Env env{c, record_of(c)};
        check(!env.engine.config_error(), "an empty allow-list is a valid config");
        expect_rejected(run(env, Scenario{}), Code::RMS_INSTRUMENT_DENIED, "empty list denies all");
    }
    covers(5);
}

void test_duplicate_intent()
{
    Env env{valid_config()};
    Scenario s;
    s.intent_id = 42;
    expect_approved(run(env, s), "first use of the idempotency key");
    env.advance(second);
    expect_rejected(run(env, s), Code::RMS_DUPLICATE_INTENT, "replayed identical intent");

    Scenario rejected;
    rejected.intent_id = 43;
    rejected.margin.reset();
    expect_rejected(run(env, rejected), Code::RMS_MARGIN, "rejected intent");
    rejected.margin = Scenario{}.margin;
    expect_rejected(run(env, rejected), Code::RMS_DUPLICATE_INTENT,
                    "a rejected key is not accepted again");
    covers(12);
}

void test_duplicate_order()
{
    Env env{valid_config()};
    Scenario s;
    s.live_ids = {d::OrderId{9'000}};  // The next client order ID is live.
    expect_rejected(run(env, s), Code::RMS_DUPLICATE_ORDER, "client order ID already live");
    Scenario ok;
    ok.intent_id = 2;
    ok.live_ids = {d::OrderId{8'999}, d::OrderId{9'001}};
    const auto res = run(env, ok);
    expect_approved(res, "no collision");
    check(res.request && res.request->client_order_id() == d::OrderId{9'000},
          "the rejected candidate ID was not consumed");
    Scenario next;
    next.intent_id = 3;
    next.live_ids = {d::OrderId{9'000}};
    env.advance(second);
    const auto res2 = run(env, next);
    expect_approved(res2, "next ID is not live");
    check(res2.request && res2.request->client_order_id() == d::OrderId{9'001},
          "client order IDs are never reused");
}

void test_market_stale()
{
    Env env{valid_config()};
    std::uint64_t id = 1;
    const auto with = [&](std::int64_t age, std::int64_t as_of_offset) {
        Scenario s;
        s.intent_id = id++;
        s.market_age = d::Duration{age};
        env.advance(second);  // Rate window; the snapshot time moves with it.
        s.market_as_of = d::Timestamp{env.clock.peek().nanoseconds_since_epoch() - as_of_offset};
        return run(env, s);
    };
    expect_approved(with(second, 0), "INV-06: age = threshold passes");
    expect_rejected(with(second + 1, 0), Code::RMS_MARKET_STALE, "INV-06: threshold + 1 rejects");
    expect_approved(with(0, second), "snapshot aged by the clock to the threshold");
    expect_rejected(with(0, second + 1), Code::RMS_MARKET_STALE, "aged by the clock past it");
    expect_rejected(with(second / 2, second / 2 + 1), Code::RMS_MARKET_STALE,
                    "stored age plus elapsed time");
    expect_rejected(with(std::numeric_limits<std::int64_t>::max(), 1), Code::RMS_MARKET_STALE,
                    "age overflow fails closed");
    covers(6);
}

void test_market_invalid()
{
    std::uint64_t id = 1;
    Env env{valid_config()};
    const auto expect = [&](Scenario s, std::string_view what) {
        s.intent_id = id++;
        env.advance(second);
        const auto res = run(env, s);
        expect_rejected(res, Code::RMS_MARKET_INVALID, what);
        return res;
    };
    Scenario s;
    s.validity.in_sequence = false;
    expect(s, "INV-06: out-of-sequence data");
    s = Scenario{};
    s.validity.not_crossed = false;
    expect(s, "crossed market");
    s = Scenario{};
    s.validity.price_valid = false;
    s.market_price.reset();
    const auto no_ref = expect(s, "no valid price");
    check(has_code(no_ref, Code::RMS_PRICE_BAND), "INV-07: missing reference also fails the band");
    s = Scenario{};
    s.market_price = px("0");
    expect(s, "zero reference price");
    s = Scenario{};
    s.market_price = px("-1");
    expect(s, "negative reference price");
    s = Scenario{};
    s.market_instrument = d::InstrumentId{102};
    expect(s, "snapshot for another instrument");
    s = Scenario{};
    s.market_as_of = d::Timestamp{base_time + 100 * second};
    expect(s, "snapshot from the future");
    covers(6);
}

void test_price_band()
{
    std::uint64_t id = 1;
    Env env{valid_config()};
    const auto limit_at = [&](std::string_view price) {
        Scenario s;
        s.intent_id = id++;
        s.limit = px(price);
        env.advance(second);
        return run(env, s);
    };
    expect_approved(limit_at("105"), "INV-07: +band passes");
    expect_rejected(limit_at("105.0001"), Code::RMS_PRICE_BAND, "INV-07: +band + 1 tick rejects");
    expect_approved(limit_at("95"), "INV-07: -band passes");
    expect_rejected(limit_at("94.9999"), Code::RMS_PRICE_BAND, "INV-07: -band - 1 tick rejects");
    expect_rejected(limit_at("0"), Code::RMS_PRICE_BAND, "zero limit price");
    expect_rejected(limit_at("-100"), Code::RMS_PRICE_BAND, "negative limit price");
    {
        r::RiskConfig c = valid_config();
        c.max_price_deviation_bps = 0u;
        c = resealed(c);
        Env exact{c, record_of(c)};
        Scenario s;
        expect_approved(run(exact, s), "zero band: exactly the reference passes");
        s.intent_id = 2;
        s.limit = px("100.0001");
        exact.advance(second);
        expect_rejected(run(exact, s), Code::RMS_PRICE_BAND, "zero band: one tick off rejects");
    }
    covers(7);
}

void test_order_size()
{
    std::uint64_t id = 1;
    const auto sized = [&](Env& env, std::int64_t qty) {
        Scenario s;
        s.intent_id = id++;
        s.quantity = qty;
        s.limit = px("10");
        s.market_price = px("10");
        s.net_position = -500;  // Keeps the worst-case position within the limit.
        env.advance(second);
        return run(env, s);
    };
    Env env{valid_config()};
    expect_approved(sized(env, 1000), "INV-08: max quantity passes");
    expect_rejected(sized(env, 1001), Code::RMS_ORDER_SIZE, "INV-08: above max quantity");

    r::RiskConfig c = valid_config();
    c.min_order_quantity = d::Quantity{10};
    c.lot_size = d::Quantity{5};
    c = resealed(c);
    Env lots{c, record_of(c)};
    expect_rejected(sized(lots, 5), Code::RMS_ORDER_SIZE, "below min quantity");
    expect_approved(sized(lots, 10), "min quantity passes");
    expect_rejected(sized(lots, 12), Code::RMS_ORDER_SIZE, "not a lot multiple");
    expect_approved(sized(lots, 15), "lot multiple passes");
    covers(8);
}

void test_notional_limit()
{
    Env env{valid_config()};
    Scenario s;
    s.quantity = 500;
    expect_approved(run(env, s), "INV-08: notional = limit passes");
    s.intent_id = 2;
    s.limit = px("100.0001");
    env.advance(second);
    expect_rejected(run(env, s), Code::RMS_NOTIONAL_LIMIT, "INV-08: notional above limit");

    // Market orders are valued at the reference widened by the band
    // (100 -> 105): 476 x 105 = 49,980 passes; 477 x 105 = 50,085 rejects.
    Scenario m;
    m.market_order();
    m.intent_id = 3;
    m.quantity = 476;
    env.advance(second);
    expect_approved(run(env, m), "market order within notional at the widened price");
    m.intent_id = 4;
    m.quantity = 477;
    env.advance(second);
    expect_rejected(run(env, m), Code::RMS_NOTIONAL_LIMIT, "market order above notional");

    Scenario overflow;
    overflow.intent_id = 5;
    overflow.quantity = 1000;
    overflow.limit = px("922337203685477.5807");  // Price x quantity overflows.
    overflow.market_price = overflow.limit;
    env.advance(second);
    const auto res = run(env, overflow);
    check(res.decision && !res.request && has_code(res, Code::RMS_NOTIONAL_LIMIT) &&
              has_code(res, Code::RMS_EXPOSURE_LIMIT),
          "notional overflow fails closed (notional and exposure)");
}

void test_open_order_limit()
{
    Env env{valid_config()};
    Scenario s;
    s.open_orders = 9;
    expect_approved(run(env, s), "INV-08: open orders below limit");
    s.intent_id = 2;
    s.open_orders = 10;
    env.advance(second);
    expect_rejected(run(env, s), Code::RMS_OPEN_ORDER_LIMIT, "INV-08: open orders at limit");
}

void test_order_rate()
{
    // INV-08: sliding window driven by ManualClock (max 3 per 1 s).
    Env env{valid_config()};
    std::uint64_t id = 1;
    const auto next = [&] {
        Scenario s;
        s.intent_id = id++;
        return run(env, s);
    };
    expect_approved(next(), "burst 1");
    expect_approved(next(), "burst 2");
    env.advance(100);
    expect_approved(next(), "burst 3");
    expect_rejected(next(), Code::RMS_ORDER_RATE, "INV-08: burst 4 exceeds the window");
    env.advance(second - 101);  // 1 ns before the first two leave the window.
    expect_rejected(next(), Code::RMS_ORDER_RATE, "window has not rolled");
    env.advance(1);  // The first two approvals are now at the window start.
    expect_approved(next(), "window rolled: first free slot");
    expect_approved(next(), "window rolled: second free slot");
    expect_rejected(next(), Code::RMS_ORDER_RATE, "window full again");
    env.advance(100);  // Burst 3 leaves the window.
    expect_approved(next(), "window rolled again");
    // Rejections do not use up the rate.
    Env quiet{valid_config()};
    for (std::uint64_t i = 1; i <= 10; ++i) {
        Scenario s;
        s.intent_id = i;
        s.margin.reset();
        (void)run(quiet, s);
    }
    Scenario ok;
    ok.intent_id = 11;
    expect_approved(run(quiet, ok), "rejected intents do not count toward the rate");
    covers(8);
}

void test_position_limit()
{
    std::uint64_t id = 1;
    Env env{valid_config()};
    const auto pos = [&](Scenario s) {
        s.intent_id = id++;
        env.advance(second);
        return run(env, s);
    };
    Scenario s;
    s.net_position = 490;
    expect_approved(pos(s), "INV-09: net 490 + buy 10 = limit");
    s.quantity = 11;
    expect_rejected(pos(s), Code::RMS_POSITION_LIMIT, "INV-09: net 490 + buy 11");
    s = Scenario{};
    s.net_position = 485;
    s.working_buy = 5;  // Includes partial fills and pending cancels.
    expect_approved(pos(s), "working buys counted: 485 + 5 + 10 = 500");
    s.working_buy = 6;
    expect_rejected(pos(s), Code::RMS_POSITION_LIMIT, "working buys counted: 501");
    s = Scenario{};
    s.side = d::Side::SELL;
    s.net_position = -495;
    s.quantity = 5;
    expect_approved(pos(s), "short side at the limit");
    s.working_sell = 1;
    expect_rejected(pos(s), Code::RMS_POSITION_LIMIT, "working sells counted on the short side");
    s = Scenario{};
    s.side = d::Side::SELL;
    s.net_position = 500;
    s.quantity = 10;
    expect_approved(pos(s), "netting: a sell against a long at the limit passes");
    s = Scenario{};
    s.net_position = 500;
    s.working_sell = 1'000;  // Worst case of the other side stays within limit.
    s.quantity = 1;
    expect_rejected(pos(s), Code::RMS_POSITION_LIMIT, "buy on a long at the limit");
    s = Scenario{};
    s.position_instrument = d::InstrumentId{102};
    expect_rejected(pos(s), Code::RMS_POSITION_LIMIT, "position for another instrument");
    s = Scenario{};
    s.working_sell = -1;
    expect_rejected(pos(s), Code::RMS_POSITION_LIMIT, "negative working quantity");
    s = Scenario{};
    s.net_position = std::numeric_limits<std::int64_t>::max();
    expect_rejected(pos(s), Code::RMS_POSITION_LIMIT, "position overflow fails closed");
    covers(9);
}

void test_exposure_limit()
{
    std::uint64_t id = 1;
    Env env{valid_config()};
    const auto evaluate = [&](Scenario s) {
        s.intent_id = id++;
        env.advance(second);
        return run(env, s);
    };
    Scenario s;  // Order notional 1,000.
    s.gross = money("199000");
    expect_approved(evaluate(s), "INV-09: gross exposure reaches the limit");
    s.gross = money("199000.0001");
    expect_rejected(evaluate(s), Code::RMS_EXPOSURE_LIMIT, "INV-09: gross exposure above limit");
    s = Scenario{};
    s.net_exposure = money("99000");
    expect_approved(evaluate(s), "net exposure reaches the limit");
    s.net_exposure = money("99000.0001");
    expect_rejected(evaluate(s), Code::RMS_EXPOSURE_LIMIT, "net exposure above limit");
    s.side = d::Side::SELL;
    s.net_position = 10;
    expect_approved(evaluate(s), "netting: a sell reduces net exposure");
    s = Scenario{};
    s.side = d::Side::SELL;
    s.net_exposure = money("-99000.0001");
    expect_rejected(evaluate(s), Code::RMS_EXPOSURE_LIMIT, "net short exposure above limit");
    s = Scenario{};
    s.gross = money("-1");
    expect_rejected(evaluate(s), Code::RMS_EXPOSURE_LIMIT, "negative gross exposure");
    covers(9);
}

void test_loss_and_drawdown()
{
    for (const bool daily : {true, false}) {
        const Code code = daily ? Code::RMS_DAILY_LOSS : Code::RMS_DRAWDOWN;
        const std::string name{d::to_string(code)};
        const d::Money limit = daily ? money("10000") : money("20000");
        const d::Money below = *limit.checked_sub(d::Money::from_units(1));
        const auto set = [&](Scenario& s, d::Money v) { (daily ? s.daily_loss : s.drawdown) = v; };

        Env env{valid_config()};  // REDUCE_ONLY
        std::uint64_t id = 1;
        const auto go = [&](Scenario s) {
            s.intent_id = id++;
            env.advance(second);
            return run(env, s);
        };
        Scenario s;
        set(s, below);
        expect_approved(go(s), name + ": just below the limit");
        set(s, limit);
        expect_rejected(go(s), code, name + ": INV-10 breach at the exact threshold");
        s.side = d::Side::SELL;
        s.net_position = 10;
        expect_approved(go(s), name + ": REDUCE_ONLY allows a reducing order");
        s.net_position = 9;
        expect_rejected(go(s), code, name + ": an order that crosses zero is not reducing");
        s.net_position = 15;
        s.working_sell = 6;
        expect_rejected(go(s), code, name + ": working orders on the same side count");
        s = Scenario{};
        set(s, money("-1"));
        expect_rejected(go(s), code, name + ": negative input fails closed");

        r::RiskConfig c = valid_config();
        c.loss_breach_policy = r::LossBreachPolicy::HALT;
        c = resealed(c);
        Env halt{c, record_of(c)};
        Scenario reducing;
        set(reducing, limit);
        reducing.side = d::Side::SELL;
        reducing.net_position = 10;
        expect_rejected(run(halt, reducing), code, name + ": HALT policy rejects reducing too");
    }
    covers(10);
}

void test_margin()
{
    std::uint64_t id = 1;
    Env env{valid_config()};
    const auto go = [&](Scenario s) {
        s.intent_id = id++;
        env.advance(second);
        return run(env, s);
    };
    Scenario s;
    s.margin.reset();
    expect_rejected(go(s), Code::RMS_MARGIN, "INV-11: unknown margin rejects");
    s.margin = r::MarginView{money("1100"), money("1000")};  // Required + buffer = available.
    expect_approved(go(s), "margin exactly sufficient with buffer");
    s.margin = r::MarginView{money("1099.9999"), money("1000")};
    expect_rejected(go(s), Code::RMS_MARGIN, "margin short by one unit");
    s.margin = r::MarginView{money("-1"), money("0")};
    expect_rejected(go(s), Code::RMS_MARGIN, "negative available margin");
    s.margin = r::MarginView{money("1000"), money("-1")};
    expect_rejected(go(s), Code::RMS_MARGIN, "negative required margin");
    covers(11);
}

// ---------------------------------------------------------------------------
// Check ordering, fail-closed inputs, identity
// ---------------------------------------------------------------------------

void test_check_ordering()
{
    // Everything fails at once: every code is recorded, in check_order.
    Env env{valid_config()};
    Scenario seed;
    seed.intent_id = 1;
    expect_approved(run(env, seed), "seed approval");
    env.journal.fail_next_append(a::MemoryFault::WRITE_FAILED);
    Scenario seed2;
    seed2.intent_id = 2;
    (void)run(env, seed2);  // Halts the journal.

    Scenario all;
    all.intent_id = 1;  // Duplicate.
    all.state = State::HALTED;
    all.kill = true;
    all.time = d::TimeHealth::BACKWARD_JUMP;
    all.unresolved = 1;
    all.health = r::ExecutionHealth::DISCONNECTED;
    all.instrument = d::InstrumentId{103};
    all.position_instrument = d::InstrumentId{104};
    all.live_ids = {d::OrderId{9'001}};
    all.market_age = d::Duration{2 * second};
    all.validity.not_crossed = false;
    all.quantity = 1001;
    all.open_orders = 10;
    all.gross = money("-1");
    all.daily_loss = money("10000");
    all.drawdown = money("20000");
    all.margin.reset();
    const auto res = run(env, all);
    std::vector<Code> expected(r::check_order.begin(), r::check_order.end());
    expected.erase(std::find(expected.begin(), expected.end(), Code::RMS_CONFIG_INVALID));
    expected.erase(std::find(expected.begin(), expected.end(), Code::RMS_ORDER_RATE));
    check(codes_of(res) == expected, "all failing codes recorded in section 3 order");
    check(res.status == Status::AUDIT_UNAVAILABLE && !res.request,
          "halted journal: not durable, nothing issued");

    // Primary is the first failing stage.
    Env env2{valid_config()};
    Scenario mixed;
    mixed.kill = true;
    mixed.market_age = d::Duration{2 * second};
    mixed.margin.reset();
    const auto res2 = run(env2, mixed);
    check(codes_of(res2) ==
              std::vector<Code>{Code::RMS_KILL_SWITCH, Code::RMS_MARKET_STALE, Code::RMS_MARGIN},
          "primary is the earliest stage; secondaries follow in order");
}

void test_fail_closed_inputs()
{
    // INV-03: a fault on each input port yields a rejection with a code.
    using Edit = std::function<void(Scenario&)>;
    const std::vector<std::pair<Code, Edit>> faults{
        {Code::RMS_TRADING_DISABLED, [](Scenario& s) { s.state = static_cast<State>(6); }},
        {Code::RMS_TIME_UNRELIABLE, [](Scenario& s) { s.time = static_cast<d::TimeHealth>(9); }},
        {Code::RMS_EXECUTION_DEGRADED,
         [](Scenario& s) { s.health = static_cast<r::ExecutionHealth>(3); }},
        {Code::RMS_MARKET_INVALID, [](Scenario& s) { s.validity.price_valid = false; }},
        {Code::RMS_POSITION_LIMIT, [](Scenario& s) { s.working_buy = -1; }},
        {Code::RMS_EXPOSURE_LIMIT, [](Scenario& s) { s.gross = money("-0.0001"); }},
        {Code::RMS_DAILY_LOSS, [](Scenario& s) { s.daily_loss = money("-0.0001"); }},
        {Code::RMS_DRAWDOWN, [](Scenario& s) { s.drawdown = money("-0.0001"); }},
        {Code::RMS_MARGIN, [](Scenario& s) { s.margin.reset(); }},
    };
    for (const auto& [code, edit] : faults) {
        Env env{valid_config()};
        Scenario s;
        edit(s);
        const auto res = run(env, s);
        check(res.decision && !res.request && res.decision->primary_code() == code,
              "INV-03: input fault rejected with " + std::string{d::to_string(code)});
    }
    // Invalid identity or exhausted IDs: no decision, nothing issued or written.
    {
        r::EngineIdentity bad = identity();
        bad.producer = d::ProducerId{0};
        Env env{valid_config(), std::nullopt, bad};
        const auto res = run(env, Scenario{});
        check(res.status == Status::INTERNAL_FAILURE && !res.decision && !res.request &&
                  env.journal.bytes().empty(),
              "invalid producer: INTERNAL_FAILURE, nothing issued or written");
    }
    {
        r::EngineIdentity near = identity();
        near.first_contract_id = d::ContractId{std::numeric_limits<std::uint64_t>::max() - 2};
        Env env{valid_config(), std::nullopt, near};
        expect_approved(run(env, Scenario{}), "last IDs usable");
        Scenario s;
        s.intent_id = 2;
        env.advance(second);
        const auto res = run(env, s);
        check(res.status == Status::INTERNAL_FAILURE && !res.request,
              "exhausted contract IDs: INTERNAL_FAILURE, no request");
    }
    {
        r::EngineIdentity near = identity();
        near.first_client_order_id = d::OrderId{std::numeric_limits<std::uint64_t>::max()};
        Env env{valid_config(), std::nullopt, near};
        const auto res = run(env, Scenario{});
        expect_approved(res, "last client order ID usable");
        Scenario s;
        s.intent_id = 2;
        env.advance(second);
        check(run(env, s).status == Status::INTERNAL_FAILURE, "exhausted client order IDs");
    }
    // Expiry overflow: the clock reading is unusable.
    {
        Env env{valid_config()};
        env.clock.set_time(d::Timestamp{std::numeric_limits<std::int64_t>::max() - second});
        const auto res = run(env, Scenario{});
        expect_rejected(res, Code::RMS_TIME_UNRELIABLE, "decision expiry overflow");
    }
    covers(3);
}

void test_fail_closed_signal_scope()
{
    Env env{valid_config()};
    Scenario s;
    s.kill = true;
    s.state = State::HALTED;
    const auto res = run(env, s);
    check(res.decision && has_code(res, Code::RMS_KILL_SWITCH) && !res.fail_closed,
          "global codes signal only in PAPER/SHADOW");
    Scenario shadow;
    shadow.intent_id = 2;
    shadow.state = State::SHADOW;
    shadow.time = d::TimeHealth::BACKWARD_JUMP;
    shadow.health = r::ExecutionHealth::DEGRADED;
    const auto res2 = run(env, shadow);
    check(res2.fail_closed == d::FailClosedCause::TIME_UNRELIABLE,
          "first global cause in check order");
    Scenario local;
    local.intent_id = 3;
    local.margin.reset();
    local.market_age = d::Duration{2 * second};
    check(!run(env, local).fail_closed, "order-scope codes do not trigger");
}

// ---------------------------------------------------------------------------
// Determinism and randomized properties (INV-01, INV-02)
// ---------------------------------------------------------------------------

struct SplitMix64 {
    std::uint64_t state;
    std::uint64_t next()
    {
        std::uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    std::int64_t range(std::int64_t lo, std::int64_t hi)  // Inclusive.
    {
        return lo + static_cast<std::int64_t>(next() % static_cast<std::uint64_t>(hi - lo + 1));
    }
    bool chance(int percent) { return range(1, 100) <= percent; }
};

Scenario random_scenario(SplitMix64& rng, std::uint64_t id)
{
    Scenario s;
    s.intent_id = rng.chance(3) && id > 1
                      ? static_cast<std::uint64_t>(rng.range(1, static_cast<std::int64_t>(id - 1)))
                      : id;
    s.side = rng.chance(50) ? d::Side::BUY : d::Side::SELL;
    s.quantity = rng.range(1, 1100);
    const std::int64_t ref = rng.range(50, 150) * 10'000;
    s.market_price = d::Price::from_units(ref);
    if (rng.chance(20)) {
        s.market_order();
    } else {
        s.limit = d::Price::from_units(ref + rng.range(-ref / 12, ref / 12));
    }
    if (rng.chance(5)) {
        s.instrument = d::InstrumentId{static_cast<std::uint64_t>(rng.range(101, 103))};
        s.market_instrument = s.instrument;
        s.position_instrument = s.instrument;
    }
    s.market_age = d::Duration{rng.range(0, second + second / 5)};
    s.validity = {!rng.chance(3), !rng.chance(3), !rng.chance(3)};
    if (!s.validity.price_valid) {
        s.market_price.reset();
    }
    s.net_position = rng.range(-520, 520);
    s.working_buy = rng.range(0, 20);
    s.working_sell = rng.range(0, 20);
    s.open_orders = static_cast<std::uint32_t>(rng.range(0, 11));
    s.unresolved = rng.chance(4) ? 1u : 0u;
    s.gross = d::Money::from_units(rng.range(0, 210'000) * 10'000);
    s.net_exposure = d::Money::from_units(rng.range(-105'000, 105'000) * 10'000);
    s.daily_loss = d::Money::from_units(rng.range(0, 10'500) * 10'000);
    s.drawdown = d::Money::from_units(rng.range(0, 21'000) * 10'000);
    if (rng.chance(5)) {
        s.margin.reset();
    } else {
        s.margin = r::MarginView{d::Money::from_units(rng.range(0, 200'000) * 10'000),
                                 d::Money::from_units(rng.range(0, 100'000) * 10'000)};
    }
    s.kill = rng.chance(4);
    s.health = rng.chance(4) ? r::ExecutionHealth::DEGRADED : r::ExecutionHealth::HEALTHY;
    s.time = rng.chance(4) ? d::TimeHealth::FORWARD_JUMP : d::TimeHealth::RELIABLE;
    const std::int64_t pick = rng.range(0, 99);
    s.state = pick < 45   ? State::PAPER
              : pick < 90 ? State::SHADOW
                          : d::all_reachable_trading_states[static_cast<std::size_t>(pick % 9)];
    return s;
}

// Independent oracle: an approval must satisfy every invariant it can see.
bool approval_is_sound(const Scenario& s)
{
    const std::int64_t ref = s.market_price ? s.market_price->units() : 0;
    const std::int64_t price = s.limit ? s.limit->units() : ref + (ref * 500 + 9'999) / 10'000;
    const std::int64_t notional = price * s.quantity;
    const bool buy = s.side == d::Side::BUY;
    const std::int64_t long_side = s.net_position + s.working_buy + (buy ? s.quantity : 0);
    const std::int64_t short_side = s.net_position - s.working_sell - (buy ? 0 : s.quantity);
    const std::int64_t net_after = s.net_exposure.units() + (buy ? notional : -notional);
    const std::int64_t same = (buy ? s.working_buy : s.working_sell) + s.quantity;
    const bool reducing = buy ? s.net_position < 0 && same <= -s.net_position
                              : s.net_position > 0 && same <= s.net_position;
    const std::int64_t unit = 10'000;
    return (s.state == State::PAPER || s.state == State::SHADOW) && !s.kill &&
           s.health == r::ExecutionHealth::HEALTHY && s.time == d::TimeHealth::RELIABLE &&
           s.unresolved == 0 && s.instrument != d::InstrumentId{103} && s.validity.all_valid() &&
           ref > 0 && s.market_age.nanoseconds() <= second &&
           (!s.limit || (price > 0 && std::abs(price - ref) * 10'000 <= ref * 500)) &&
           s.quantity >= 1 && s.quantity <= 1000 && notional <= 50'000 * unit &&
           s.open_orders < 10 && std::abs(long_side) <= 500 && std::abs(short_side) <= 500 &&
           s.gross.units() + notional <= 200'000 * unit && std::abs(net_after) <= 100'000 * unit &&
           (s.daily_loss.units() < 10'000 * unit || reducing) &&
           (s.drawdown.units() < 20'000 * unit || reducing) && s.margin &&
           s.margin->required.units() + 100 * unit <= s.margin->available.units();
}

void test_randomized_determinism()
{
    constexpr int runs = 10'000;
    Env first{valid_config()};
    Env second_env{valid_config()};
    SplitMix64 rng{0x5EED'2026'0930ull};
    int identical = 0;
    int approvals = 0;
    int unsound = 0;
    int out_of_order = 0;
    int rate_violations = 0;
    std::set<std::uint64_t> approved_intents;
    std::set<std::uint64_t> request_decisions;
    std::set<std::uint64_t> client_orders;
    std::deque<std::int64_t> approval_times;
    bool duplicate_approval = false;
    std::array<int, 22> seen{};
    for (int i = 0; i < runs; ++i) {
        const auto s = random_scenario(rng, static_cast<std::uint64_t>(i + 1));
        const std::int64_t step = rng.range(0, 20'000'000);  // Dense enough to hit the rate.
        first.advance(step);
        second_env.advance(step);
        const auto a1 = run(first, s);
        const auto a2 = run(second_env, s);
        const bool same = a1.status == a2.status && a1.decision == a2.decision &&
                          a1.request == a2.request && a1.fail_closed == a2.fail_closed;
        identical += same ? 1 : 0;
        out_of_order += in_check_order(codes_of(a1)) ? 0 : 1;
        for (const Code code : codes_of(a1)) {
            ++seen[static_cast<std::size_t>(code)];
        }
        if (a1.request) {
            ++approvals;
            unsound += approval_is_sound(s) ? 0 : 1;
            duplicate_approval = !approved_intents.insert(s.intent_id).second || duplicate_approval;
            duplicate_approval =
                !request_decisions.insert(a1.request->decision_id().value()).second ||
                duplicate_approval;
            duplicate_approval =
                !client_orders.insert(a1.request->client_order_id().value()).second ||
                duplicate_approval;
            const std::int64_t now = first.clock.peek().nanoseconds_since_epoch();
            while (!approval_times.empty() && approval_times.front() <= now - second) {
                approval_times.pop_front();
            }
            approval_times.push_back(now);
            rate_violations += approval_times.size() > 3 ? 1 : 0;
        } else {
            check(a1.decision.has_value() && a1.decision->primary_code().has_value(),
                  "every non-approval carries a primary code");
        }
    }
    check(identical == runs, "INV-02: identical decisions across 10,000 randomized evaluations");
    check(first.journal.bytes() == second_env.journal.bytes(),
          "INV-02: identical journal bytes (decision hash chain)");
    check(unsound == 0, "no approval violates an invariant (independent oracle)");
    check(out_of_order == 0, "codes always in check order");
    check(rate_violations == 0, "no approval exceeds the rate window");
    check(!duplicate_approval, "INV-01/12: one request per decision, key, and client order ID");
    check(approvals > 100 && approvals < runs, "the random mix approves and rejects");
    for (std::size_t c = 0; c < seen.size(); ++c) {
        if (c == static_cast<std::size_t>(Code::RMS_AUDIT_UNAVAILABLE) ||
            c == static_cast<std::size_t>(Code::RMS_CONFIG_INVALID) ||
            c == static_cast<std::size_t>(Code::RMS_DUPLICATE_ORDER)) {
            continue;  // Need a journal fault, a bad config, or a live ID.
        }
        check(seen[c] > 0, "random mix emits " + std::string{d::to_string(static_cast<Code>(c))});
    }

    // INV-01: every request has exactly one APPROVED decision before it in
    // the journal.
    const auto records = first.journal.read_all();
    check(records.has_value(), "journal verifies");
    if (records.has_value()) {
        std::map<std::uint64_t, std::uint8_t> journaled;
        for (const auto& rec : records.value()) {
            const auto [decision, type] = decision_id_and_type(rec.payload);
            check(journaled.emplace(decision, type).second, "decision IDs unique in the journal");
        }
        int matched = 0;
        for (const std::uint64_t decision : request_decisions) {
            const auto it = journaled.find(decision);
            matched += it != journaled.end() && it->second == static_cast<std::uint8_t>(
                                                                  d::RiskDecisionType::APPROVED)
                           ? 1
                           : 0;
        }
        check(matched == approvals, "INV-01: every request has a journaled APPROVED decision");
        const auto approved_in_journal =
            std::count_if(journaled.begin(), journaled.end(), [](const auto& kv) {
                return kv.second == static_cast<std::uint8_t>(d::RiskDecisionType::APPROVED);
            });
        check(approved_in_journal == approvals, "no APPROVED decision without its request");
    }
    covers(1);
    covers(2);
    covers(12);
}

// ---------------------------------------------------------------------------
// Source scans (no I/O or ambient time; INV-19; D7 issuer placement)
// ---------------------------------------------------------------------------

constexpr std::array<std::string_view, 37> banned_tokens{
    // Ambient time (as in clock_test and audit_journal_test).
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
    // I/O, environment, randomness.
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
    "<random>",
    "rand(",
    // INV-19 and rule 3: no strategy, execution, or adapter code in RMS.
    "trading_platform/strategy",
    "trading_platform/execution",
    "trading_platform/adapters",
};

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

std::vector<std::string> banned_tokens_in(const std::filesystem::path& file)
{
    std::vector<std::string> found;
    const std::string text = read_text(file);
    for (const std::string_view token : banned_tokens) {
        if (text.find(token) != std::string::npos) {
            found.emplace_back(token);
        }
    }
    return found;
}

std::string without_whitespace(const std::string& text)
{
    std::string out;
    for (const char c : text) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            out.push_back(c);
        }
    }
    return out;
}

// What a file does with the issuer and the key.
struct IssuerUse {
    bool defines_issuer;  // class ExecutionRequestIssuer { ... }
    bool names_issue;     // ExecutionRequestIssuer::issue( (definition or call)
    bool issues_request;  // ExecutionRequest::issue( ... ) call or ExecutionIssuanceKey{}
};

IssuerUse issuer_use(const std::filesystem::path& file)
{
    const std::string text = without_whitespace(read_text(file));
    return IssuerUse{
        text.find("classExecutionRequestIssuer{") != std::string::npos ||
            text.find("classExecutionRequestIssuerfinal{") != std::string::npos,
        text.find("ExecutionRequestIssuer::issue(") != std::string::npos,
        text.find("ExecutionRequest::issue(") != std::string::npos ||
            text.find("ExecutionIssuanceKey{}") != std::string::npos,
    };
}

void test_source_scans(const std::filesystem::path& root)
{
    int scanned = 0;
    for (const auto& dir : {root / "include" / "trading_platform" / "rms", root / "src" / "rms"}) {
        std::error_code ec;
        check(std::filesystem::is_directory(dir, ec), "rms directory exists: " + dir.string());
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            ++scanned;
            for (const std::string& token : banned_tokens_in(it->path())) {
                check(false, "banned token '" + token + "' in " + it->path().string());
            }
        }
        check(!ec, "rms directory scanned without error");
    }
    check(scanned == 6, "all rms headers and sources scanned");
    const auto adapter_hits =
        banned_tokens_in(root / "src" / "adapter_file_journal" / "file_journal.cpp");
    check(!adapter_hits.empty(), "scan detects file I/O in the adapter (positive control)");
    covers(19);

    // D7: in production code (include/ and src/), only rms/issuer.hpp defines
    // the issuer, and only src/rms/risk_engine.cpp defines issue() and
    // creates the key.
    const auto issuer_header = root / "include" / "trading_platform" / "rms" / "issuer.hpp";
    const auto engine_source = root / "src" / "rms" / "risk_engine.cpp";
    int production_files = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp" && ext != ".h")) {
                continue;
            }
            ++production_files;
            const IssuerUse use = issuer_use(it->path());
            const bool is_header = std::filesystem::equivalent(it->path(), issuer_header, ec);
            const bool is_engine = std::filesystem::equivalent(it->path(), engine_source, ec);
            check(use.defines_issuer == is_header,
                  "ExecutionRequestIssuer defined only in rms/issuer.hpp: " + it->path().string());
            check(use.names_issue == is_engine,
                  "issuer used only in src/rms/risk_engine.cpp: " + it->path().string());
            check(use.issues_request == is_engine,
                  "requests issued with the key only in src/rms/risk_engine.cpp: " +
                      it->path().string());
        }
        check(!ec, "production tree scanned without error");
    }
    check(production_files >= 15, "all production headers and sources scanned");

    // Positive control: the TPLAT-010 test's stand-in is found by the matcher
    // (it is a test file, outside the production tree, and never links rms).
    const IssuerUse stand_in = issuer_use(root / "tests" / "test_domain_contracts.cpp");
    check(stand_in.defines_issuer && stand_in.names_issue && stand_in.issues_request,
          "matcher finds the test stand-in issuer (positive control)");
    covers(1);
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: rms_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_documents(root);
    test_approval_and_journal();
    test_trading_disabled();
    test_kill_switch();
    test_audit_unavailable();
    test_time_unreliable();
    test_config_invalid();
    test_checksum();
    test_reconciliation_required();
    test_restart_safeguard();
    test_execution_degraded();
    test_instrument_denied();
    test_duplicate_intent();
    test_duplicate_order();
    test_market_stale();
    test_market_invalid();
    test_price_band();
    test_order_size();
    test_notional_limit();
    test_open_order_limit();
    test_order_rate();
    test_position_limit();
    test_exposure_limit();
    test_loss_and_drawdown();
    test_margin();
    test_check_ordering();
    test_fail_closed_inputs();
    test_fail_closed_signal_scope();
    test_randomized_determinism();
    test_source_scans(root);

    for (const Code code : d::all_rejection_codes) {
        check(g_primary_seen[static_cast<std::size_t>(code)],
              "dedicated test emits " + std::string{d::to_string(code)} + " as primary code");
    }
    for (int inv = 1; inv <= 19; ++inv) {
        check(g_invariant_tested[static_cast<std::size_t>(inv)],
              "invariant INV-" + std::to_string(inv) + " covered");
    }

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("rms_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
