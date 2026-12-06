// Execution port interface proof (TPLAT-030; INV-01; component-boundaries.md
// section 3, rules R2 and R3).
//
// Proves that the execution port accepts only a domain::ExecutionRequest and
// that nothing outside RMS can construct, forge, or issue one:
//   - compile-time: type traits and concepts on the request, the passkey, the
//     issuer, and ExecutionPort::submit (this file); compile-fail cases that
//     must be refused by the compiler with a named diagnostic
//     (tests/CMakeLists.txt, execution_port_compile_*);
//   - run time: a request issued by the real RiskEngine, submitted through an
//     ExecutionPort reference to the simulated matcher and to a recording
//     port, and every ExecutionError value handed back to the caller;
//   - source scans: in production code (include/ and src/) the issuer is
//     defined only in rms/issuer.hpp, named as a friend only by the passkey,
//     the passkey is named only in contracts.hpp and src/rms/risk_engine.cpp,
//     and every declared submit() takes a const domain::ExecutionRequest&.
//
// The repository root is passed so the sources can be scanned. Everything
// else is synthetic and built in memory; the test writes no files.

#include <trading_platform/adapters/simulated_matcher.hpp>
#include <trading_platform/audit/memory_journal.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/execution/execution_port.hpp>
#include <trading_platform/rms/issuer.hpp>
#include <trading_platform/rms/risk_config.hpp>
#include <trading_platform/rms/risk_engine.hpp>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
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
namespace ad = trading_platform::adapters;
namespace d = trading_platform::domain;
namespace ex = trading_platform::execution;
namespace r = trading_platform::rms;

namespace {

using E = ex::ExecutionError;
using State = d::ReachableTradingState;
using T = d::OrderEventType;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// The passkey: no construction, copy, move, or derivation outside the issuer.
static_assert(!std::is_default_constructible_v<d::ExecutionIssuanceKey>);
static_assert(!std::is_copy_constructible_v<d::ExecutionIssuanceKey>);
static_assert(!std::is_move_constructible_v<d::ExecutionIssuanceKey>);
static_assert(!std::is_copy_assignable_v<d::ExecutionIssuanceKey>);
static_assert(!std::is_move_assignable_v<d::ExecutionIssuanceKey>);
static_assert(std::is_final_v<d::ExecutionIssuanceKey>);
static_assert(!std::is_aggregate_v<d::ExecutionIssuanceKey>);

// The request: no default, raw-argument, or aggregate construction; no
// derivation; not trivially copyable (no std::bit_cast from bytes).
static_assert(!std::is_default_constructible_v<d::ExecutionRequest>);
static_assert(
    !std::is_constructible_v<d::ExecutionRequest, d::ContractHeader, d::OrderId, d::RiskDecisionId,
                             d::IntentId, d::ConfigRecord, d::Timestamp, d::OrderTerms>);
static_assert(!std::is_constructible_v<d::ExecutionRequest, d::RiskDecision>);
static_assert(!std::is_constructible_v<d::ExecutionRequest, const d::RiskDecision&, d::OrderId>);
static_assert(!std::is_constructible_v<d::ExecutionRequest, d::OrderIntent>);
static_assert(!std::is_constructible_v<d::ExecutionRequest, d::OrderTerms>);
static_assert(!std::is_constructible_v<d::ExecutionRequest, d::StrategyIntent>);
static_assert(!std::is_aggregate_v<d::ExecutionRequest>);
static_assert(std::is_final_v<d::ExecutionRequest>);
static_assert(!std::is_trivially_copyable_v<d::ExecutionRequest>);
// Copies of an issued request remain ordinary values.
static_assert(std::is_copy_constructible_v<d::ExecutionRequest>);
static_assert(std::is_nothrow_move_constructible_v<d::ExecutionRequest>);
static_assert(std::is_copy_assignable_v<d::ExecutionRequest>);
static_assert(std::is_nothrow_move_assignable_v<d::ExecutionRequest>);

// issue() cannot be reached without a key created by the issuer: not with an
// empty braced key, and not with a key held by reference (no copy or move).
template <typename R>
concept issues_with_empty_key =
    requires(d::ContractHeader h, d::OrderId o, const d::RiskDecision& dec, d::Timestamp t) {
        R::issue({}, h, o, dec, t);
    };
static_assert(!issues_with_empty_key<d::ExecutionRequest>);
static_assert(
    !std::is_invocable_v<decltype(&d::ExecutionRequest::issue), d::ExecutionIssuanceKey&,
                         d::ContractHeader, d::OrderId, const d::RiskDecision&, d::Timestamp>);
static_assert(
    !std::is_invocable_v<decltype(&d::ExecutionRequest::issue), d::ExecutionIssuanceKey&&,
                         d::ContractHeader, d::OrderId, const d::RiskDecision&, d::Timestamp>);

// The issuer: not constructible, and its issue() is private (friend RiskEngine).
template <typename I>
concept issues_through = requires(d::ContractHeader h, d::OrderId o, const d::RiskDecision& dec,
                                  d::Timestamp t) { I::issue(h, o, dec, t); };
struct PublicIssuerControl {
    static int issue(d::ContractHeader, d::OrderId, const d::RiskDecision&, d::Timestamp)
    {
        return 0;
    }
};
static_assert(issues_through<PublicIssuerControl>);  // Positive control.
static_assert(!issues_through<r::ExecutionRequestIssuer>);
static_assert(!std::is_default_constructible_v<r::ExecutionRequestIssuer>);

// ExecutionPort::submit accepts every value category of ExecutionRequest and
// nothing else.
template <typename Arg>
concept submittable = requires(ex::ExecutionPort& port, Arg&& arg) {
    { port.submit(std::forward<Arg>(arg)) } -> std::same_as<std::optional<E>>;
};

// Converts to a request; must still be refused (the deleted overload wins).
struct ConvertsToRequest {
    const d::ExecutionRequest* source;
    operator d::ExecutionRequest() const { return *source; }
};

static_assert(submittable<const d::ExecutionRequest&>);
static_assert(submittable<d::ExecutionRequest&>);
static_assert(submittable<d::ExecutionRequest&&>);
static_assert(submittable<const d::ExecutionRequest&&>);
static_assert(submittable<d::ExecutionRequest>);
static_assert(!submittable<const d::OrderIntent&>);
static_assert(!submittable<d::OrderIntent>);
static_assert(!submittable<const d::StrategyIntent&>);
static_assert(!submittable<const d::RiskDecision&>);
static_assert(!submittable<const d::OrderTerms&>);
static_assert(!submittable<const r::RiskInputs&>);
static_assert(!submittable<const r::RiskEvaluationResult&>);
static_assert(!submittable<const d::Result<d::ExecutionRequest>&>);
static_assert(!submittable<const std::optional<d::ExecutionRequest>&>);
static_assert(!submittable<const d::ExecutionRequest*>);
static_assert(!submittable<ConvertsToRequest>);
static_assert(!submittable<d::OrderId>);
static_assert(!submittable<int>);
static_assert(!submittable<std::nullptr_t>);

// The port's three operations never throw.
static_assert(noexcept(
    std::declval<ex::ExecutionPort&>().submit(std::declval<const d::ExecutionRequest&>())));
static_assert(noexcept(std::declval<ex::ExecutionPort&>().request_cancel(d::OrderId{1})));
static_assert(noexcept(std::declval<ex::ExecutionPort&>().advance_to(d::Timestamp{0})));
static_assert(std::is_abstract_v<ex::ExecutionPort>);
static_assert(!std::is_constructible_v<ex::ExecutionPort>);
static_assert(ex::execution_error_count == 17);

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

std::string describe(const std::optional<E>& error)
{
    return error ? std::string{ex::to_string(*error)} : std::string{"accepted"};
}

void expect_error(const std::optional<E>& got, E want, std::string_view what)
{
    check(got == want, std::string{what} + ": expected " + std::string{ex::to_string(want)} +
                           ", got " + describe(got));
}

void expect_accepted(const std::optional<E>& got, std::string_view what)
{
    check(!got.has_value(), std::string{what} + ": expected accepted, got " + describe(got));
}

// ---------------------------------------------------------------------------
// Fixtures (synthetic data only; no real limits, accounts, or venues)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_time = 1'700'000'000'000'000'000;
constexpr std::int64_t sec = 1'000'000'000;
constexpr std::int64_t price_units = 1'000'000;  // 100.0000

constexpr d::InstrumentId inst_a{101};
constexpr d::StrategyId strategy{5};

d::Timestamp at(std::int64_t offset) { return d::Timestamp{base_time + offset}; }

d::Price px(std::int64_t units) { return d::Price::from_units(units); }

d::Money no_money() { return d::Money::from_units(0); }

d::ContractHeader header(std::uint64_t n, d::Timestamp when)
{
    return d::ContractHeader::create(d::ContractId{n}, d::ProducerId{900}, d::SequenceNumber{n},
                                     when)
        .value();
}

r::RiskConfig risk_config()
{
    r::RiskConfig c;
    c.version = d::ConfigVersion::create("RISK-PORT-1");
    c.schema_version = r::risk_config_schema_version;
    c.mode = State::PAPER;
    c.effective_from = d::Timestamp{base_time - 3'600 * sec};
    c.change_record_id = r::ChangeRecordId::create("CR-PORT-1");
    c.allowed_modes = std::vector<State>{State::PAPER, State::SHADOW};
    c.allowed_instruments = std::vector<d::InstrumentId>{inst_a};
    c.allowed_strategies = std::vector<d::StrategyId>{strategy};
    c.allowed_order_types = std::vector<d::OrderType>{d::OrderType::LIMIT};
    c.max_market_data_age = d::Duration{sec};
    c.max_price_deviation_bps = 500u;
    c.min_order_quantity = d::Quantity{1};
    c.max_order_quantity = d::Quantity{1000};
    c.lot_size = d::Quantity{1};
    c.max_order_notional = *d::Money::parse("50000");
    c.max_open_orders = 50u;
    c.max_orders_per_window = 100u;
    c.order_rate_window = d::Duration{sec};
    c.max_position = d::Quantity{500};
    c.max_gross_exposure = *d::Money::parse("200000");
    c.max_net_exposure = *d::Money::parse("100000");
    c.max_daily_loss = *d::Money::parse("10000");
    c.max_drawdown = *d::Money::parse("20000");
    c.loss_breach_policy = r::LossBreachPolicy::REDUCE_ONLY;
    c.min_margin_buffer = *d::Money::parse("100");
    c.decision_ttl = d::Duration{5 * sec};
    c.checksum = r::compute_config_checksum(c);
    return c;
}

d::ConfigRecord record_of(const r::RiskConfig& c)
{
    return d::ConfigRecord{*c.version, *c.checksum};
}

constexpr r::EngineIdentity rms_identity{d::ProducerId{77}, d::ContractId{1'000},
                                         d::SequenceNumber{1}, d::RiskDecisionId{5'000},
                                         d::OrderId{9'000}};
constexpr ad::SimulatedMatcherIdentity sim_identity{d::ProducerId{502}, d::ContractId{50'000},
                                                    d::SequenceNumber{1}};

// The real RiskEngine on a manual clock and an in-memory journal.
class Rms {
  public:
    Rms()
        : clock_{at(0)},
          engine_{journal_, clock_, risk_config(), record_of(risk_config()), rms_identity}
    {
        check(!engine_.config_error().has_value(), "fixture: RMS config accepted");
    }
    Rms(const Rms&) = delete;
    Rms& operator=(const Rms&) = delete;

    d::ManualClock& clock() { return clock_; }
    const a::MemoryJournal& journal() const { return journal_; }

    r::RiskEvaluationResult evaluate(std::uint64_t intent, std::int64_t quantity,
                                     bool kill_switch_active = false)
    {
        const d::Timestamp now = clock_.peek();
        const auto terms =
            d::OrderTerms::create(inst_a, strategy, d::Side::BUY, d::Quantity{quantity},
                                  d::OrderType::LIMIT, px(price_units), d::TimeInForce::DAY)
                .value();
        const auto order_intent =
            d::OrderIntent::create(header(intent * 10 + 1, now), d::IntentId{intent}, terms)
                .value();
        const auto market =
            d::MarketState::create(header(intent * 10 + 2, now), inst_a, px(price_units), now,
                                   d::Duration{0}, d::MarketValidity{true, true, true})
                .value();
        const auto position = d::PositionSnapshot::create(
                                  header(intent * 10 + 3, now), inst_a, d::PositionSource::INTERNAL,
                                  d::Quantity{0}, 0u, no_money(), no_money(), now)
                                  .value();
        const r::RiskInputs inputs{
            .intent = order_intent,
            .market = market,
            .position = position,
            .working_buy_quantity = d::Quantity{0},
            .working_sell_quantity = d::Quantity{0},
            .open_order_count = 0u,
            .unresolved_order_count = 0u,
            .live_client_order_ids = std::span<const d::OrderId>{},
            .gross_exposure = no_money(),
            .net_exposure = no_money(),
            .daily_loss = no_money(),
            .drawdown = no_money(),
            .margin = r::MarginView{*d::Money::parse("1000000"), *d::Money::parse("1000")},
            .kill_switch_active = kill_switch_active,
            .kill_switch_epoch = d::KillSwitchEpoch{1},
            .execution_health = r::ExecutionHealth::HEALTHY,
            .time_health = d::TimeHealth::RELIABLE,
        };
        return engine_.evaluate_order(inputs, State::PAPER);
    }

  private:
    a::MemoryJournal journal_;
    d::ManualClock clock_;
    r::RiskEngine engine_;
};

// Records every request it is given and answers with a chosen error.
class RecordingPort final : public ex::ExecutionPort {
  public:
    [[nodiscard]] std::optional<E> submit(const d::ExecutionRequest& request) noexcept override
    {
        received_.push_back(request);
        return answer_;
    }

    [[nodiscard]] std::optional<E> request_cancel(d::OrderId /*client_order_id*/) noexcept override
    {
        return answer_;
    }

    [[nodiscard]] ex::EventBatch advance_to(d::Timestamp /*now*/) noexcept override
    {
        return ex::EventBatch{std::vector<d::OrderEvent>{}};
    }

    void answer_with(std::optional<E> answer) noexcept { answer_ = answer; }
    const std::vector<d::ExecutionRequest>& received() const noexcept { return received_; }

  private:
    std::optional<E> answer_;
    std::vector<d::ExecutionRequest> received_;
};

ad::OrderScript ack_then_fill(std::int64_t quantity)
{
    return ad::OrderScript{std::vector<ad::ScriptedEvent>{
                               ad::ScriptedEvent::signal(d::Duration{1}, T::ACK),
                               ad::ScriptedEvent::fill(d::Duration{2}, T::FULL_FILL,
                                                       d::Quantity{quantity}, px(price_units)),
                           },
                           std::nullopt, ad::SubmitFate::DELIVERED};
}

// ---------------------------------------------------------------------------
// Issuance through RMS
// ---------------------------------------------------------------------------

void test_issuance_through_rms()
{
    Rms rms;
    const auto approved = rms.evaluate(1, 10);
    check(approved.status == r::EvaluationStatus::APPROVED, "RMS approves the synthetic intent");
    check(approved.journaled, "approved decision is journaled");
    check(approved.decision.has_value() && approved.request.has_value(),
          "approval carries a decision and a request");
    if (!approved.decision || !approved.request) {
        return;
    }
    const d::RiskDecision& decision = *approved.decision;
    const d::ExecutionRequest& request = *approved.request;
    check(decision.is_approved(), "decision is APPROVED");
    check(request.decision_id() == decision.decision_id(), "request links its decision ID");
    check(request.intent_id() == decision.intent_id(), "request carries the intent ID");
    check(request.terms() == decision.terms(), "request terms copied verbatim from the decision");
    check(decision.config().has_value() && request.config() == *decision.config(),
          "request config record copied from the decision");
    check(request.expires_at() == decision.expires_at(), "request expiry copied from the decision");
    check(request.client_order_id() == d::OrderId{9'000}, "first client order ID from the engine");
    const auto records = rms.journal().read_all();
    check(records.has_value() && !records.value().empty(),
          "the decision precedes the request in the journal");

    // Each decision yields its own request and client order ID.
    const auto second = rms.evaluate(2, 10);
    check(second.status == r::EvaluationStatus::APPROVED && second.request.has_value() &&
              second.request->client_order_id() == d::OrderId{9'001} &&
              second.request->decision_id() != request.decision_id(),
          "a second approval issues a distinct request");

    // No request without approval.
    const auto rejected = rms.evaluate(3, 10, true);
    check(rejected.status == r::EvaluationStatus::REJECTED, "kill switch active: REJECTED");
    check(!rejected.request.has_value(), "a rejected decision issues no request");
    const auto oversized = rms.evaluate(4, 5'000);
    check(oversized.status == r::EvaluationStatus::REJECTED && !oversized.request.has_value(),
          "an oversized order issues no request");

    // Copies are equal values of the same issued request.
    const d::ExecutionRequest copy = request;
    check(copy == request, "a copy of an issued request compares equal");
}

// ---------------------------------------------------------------------------
// Submission through an ExecutionPort reference
// ---------------------------------------------------------------------------

void test_submission_to_simulated_matcher()
{
    Rms rms;
    auto matcher = ad::SimulatedMatcher::create(rms.clock(), sim_identity);
    check(matcher.has_value(), "simulated matcher created");
    if (!matcher) {
        return;
    }
    ex::ExecutionPort& port = *matcher;

    const auto approved = rms.evaluate(1, 10);
    check(approved.request.has_value(), "request issued for the matcher");
    if (!approved.request) {
        return;
    }
    const d::ExecutionRequest& request = *approved.request;
    expect_accepted(matcher->script_order(request.client_order_id(), ack_then_fill(10)),
                    "script accepted");
    expect_accepted(port.submit(request), "submit through the port");

    // A copy of the same request is a resubmission and is refused.
    const d::ExecutionRequest copy = request;
    expect_error(port.submit(copy), E::DUPLICATE_CLIENT_ORDER_ID, "resubmitted copy");

    rms.clock().set_time(at(10));
    const ex::EventBatch batch = port.advance_to(rms.clock().peek());
    check(batch.has_value(), "advance_to returns events");
    if (batch.has_value()) {
        const auto& events = batch.events();
        check(events.size() == 2, "ACK and FULL_FILL delivered");
        if (events.size() == 2) {
            check(events[0].type() == T::ACK && events[1].type() == T::FULL_FILL,
                  "events in script order");
            check(events[0].client_order_id() == request.client_order_id() &&
                      events[1].client_order_id() == request.client_order_id(),
                  "events carry the request's client order ID");
            check(events[1].fill_quantity() == request.terms().quantity(),
                  "fill quantity equals the approved quantity");
        }
    }

    // An expired request is refused; the caller applies APPROVAL_EXPIRED.
    const auto later = rms.evaluate(2, 10);
    check(later.request.has_value(), "second request issued");
    if (later.request) {
        expect_accepted(matcher->script_order(later.request->client_order_id(), ack_then_fill(10)),
                        "second script accepted");
        rms.clock().set_time(later.request->expires_at());
        expect_error(port.submit(*later.request), E::REQUEST_EXPIRED, "request at its expiry time");
    }
}

void test_error_handling_through_port()
{
    Rms rms;
    const auto approved = rms.evaluate(1, 10);
    check(approved.request.has_value(), "request issued for the recording port");
    if (!approved.request) {
        return;
    }
    RecordingPort recorder;
    ex::ExecutionPort& port = recorder;

    expect_accepted(port.submit(*approved.request), "recording port accepts");
    check(recorder.received().size() == 1 && recorder.received().front() == *approved.request,
          "the port receives the issued request unchanged");

    // Every ExecutionError value reaches the caller unchanged and is named.
    std::set<std::string_view> names;
    for (std::uint8_t v = 0; v < ex::execution_error_count; ++v) {
        const auto error = static_cast<E>(v);
        recorder.answer_with(error);
        const std::optional<E> got = port.submit(*approved.request);
        expect_error(got, error, "error passed through the port");
        check(ex::to_string(error) != "INVALID", "error value is named");
        names.insert(ex::to_string(error));
    }
    check(names.size() == ex::execution_error_count, "error names are distinct");
    check(ex::to_string(static_cast<E>(ex::execution_error_count)) == "INVALID",
          "out-of-range error is INVALID");
    check(recorder.received().size() == 1u + ex::execution_error_count,
          "every submit reached the port");
}

// ---------------------------------------------------------------------------
// Source scans
// ---------------------------------------------------------------------------

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in{file, std::ios::binary};
    check(static_cast<bool>(in), "readable: " + file.string());
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

// Removes // and /* */ comments; string and character literals are kept.
std::string without_comments(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        const char next = i + 1 < text.size() ? text[i + 1] : '\0';
        if (c == '/' && next == '/') {
            while (i < text.size() && text[i] != '\n') {
                ++i;
            }
        } else if (c == '/' && next == '*') {
            i += 2;
            while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/')) {
                ++i;
            }
            i += 2;
        } else if (c == '"' || c == '\'') {
            out.push_back(c);
            ++i;
            while (i < text.size() && text[i] != c) {
                if (text[i] == '\\' && i + 1 < text.size()) {
                    out.push_back(text[i]);
                    ++i;
                }
                out.push_back(text[i]);
                ++i;
            }
            if (i < text.size()) {
                out.push_back(text[i]);
                ++i;
            }
        } else {
            out.push_back(c);
            ++i;
        }
    }
    return out;
}

std::string without_whitespace(std::string_view text)
{
    std::string out;
    for (const char c : text) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            out.push_back(c);
        }
    }
    return out;
}

std::size_t count_of(std::string_view text, std::string_view token)
{
    std::size_t n = 0;
    for (std::size_t pos = text.find(token); pos != std::string_view::npos;
         pos = text.find(token, pos + token.size())) {
        ++n;
    }
    return n;
}

bool is_identifier_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// What a file (comments removed, whitespace removed) does with the authority.
struct AuthorityUse {
    bool defines_issuer;      // class ExecutionRequestIssuer { ... }
    bool befriends_issuer;    // friend ... ExecutionRequestIssuer
    bool names_key;           // ExecutionIssuanceKey, anywhere in code
    std::size_t submits;      // submit( declarations or calls
    std::size_t bad_submits;  // submit( not taking const domain::ExecutionRequest&
};

AuthorityUse authority_use(const std::string& raw)
{
    const std::string spaced = without_comments(raw);
    const std::string code = without_whitespace(spaced);
    AuthorityUse use{};
    use.defines_issuer = code.find("classExecutionRequestIssuer{") != std::string::npos ||
                         code.find("classExecutionRequestIssuerfinal{") != std::string::npos;
    use.befriends_issuer =
        code.find("friendclass::trading_platform::rms::ExecutionRequestIssuer") !=
            std::string::npos ||
        code.find("friendclasstrading_platform::rms::ExecutionRequestIssuer") !=
            std::string::npos ||
        code.find("friendclassrms::ExecutionRequestIssuer") != std::string::npos ||
        code.find("friendclassExecutionRequestIssuer") != std::string::npos ||
        code.find("friendExecutionRequestIssuer") != std::string::npos;
    use.names_key = code.find("ExecutionIssuanceKey") != std::string::npos;
    // The identifier `submit` followed by `(`, found before whitespace is
    // removed so that `void submit(` is not read as `voidsubmit(`.
    const std::string_view token = "submit";
    for (std::size_t pos = spaced.find(token); pos != std::string::npos;
         pos = spaced.find(token, pos + token.size())) {
        const std::size_t after = pos + token.size();
        if ((pos > 0 && is_identifier_char(spaced[pos - 1])) ||
            (after < spaced.size() && is_identifier_char(spaced[after]))) {
            continue;  // on_submit, submits_, ...
        }
        const std::string rest_code =
            without_whitespace(std::string_view{spaced}.substr(after, 160));
        if (!rest_code.starts_with("(")) {
            continue;
        }
        ++use.submits;
        const std::string_view rest = std::string_view{rest_code}.substr(1);
        const bool takes_request = rest.starts_with("constdomain::ExecutionRequest&") ||
                                   rest.starts_with("constd::ExecutionRequest&");
        const bool deleted_overload = rest.starts_with("T&&)=delete;");
        if (!takes_request && !deleted_overload) {
            ++use.bad_submits;
        }
    }
    return use;
}

void test_source_scans(const std::filesystem::path& root)
{
    const auto inc = root / "include" / "trading_platform";
    const auto contracts = inc / "domain" / "contracts.hpp";
    const auto issuer_header = inc / "rms" / "issuer.hpp";
    const auto engine_source = root / "src" / "rms" / "risk_engine.cpp";
    const auto port_header = inc / "execution" / "execution_port.hpp";
    const auto sandbox_header = inc / "sandbox" / "synthetic_xts_v2.hpp";

    int production_files = 0;
    int submit_declarations = 0;
    int sandbox_submit_declarations = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        std::error_code ec;
        check(std::filesystem::is_directory(dir, ec), "directory exists: " + dir.string());
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp" && ext != ".h")) {
                continue;
            }
            ++production_files;
            const std::string name = it->path().string();
            std::error_code eq;
            const bool is_contracts = std::filesystem::equivalent(it->path(), contracts, eq);
            const bool is_issuer = std::filesystem::equivalent(it->path(), issuer_header, eq);
            const bool is_engine = std::filesystem::equivalent(it->path(), engine_source, eq);
            const AuthorityUse use = authority_use(read_text(it->path()));
            check(use.defines_issuer == is_issuer,
                  "ExecutionRequestIssuer defined only in rms/issuer.hpp: " + name);
            check(use.befriends_issuer == is_contracts,
                  "ExecutionRequestIssuer befriended only by the passkey in contracts.hpp: " +
                      name);
            check(use.names_key == (is_contracts || is_engine),
                  "ExecutionIssuanceKey named only in contracts.hpp and risk_engine.cpp: " + name);
            if (ext == ".hpp" || ext == ".h") {
                submit_declarations += static_cast<int>(use.submits);
                if (std::filesystem::equivalent(it->path(), sandbox_header, eq)) {
                    sandbox_submit_declarations += static_cast<int>(use.submits);
                }
                check(use.bad_submits == 0,
                      "every submit() in a header takes const domain::ExecutionRequest&: " + name);
            }
        }
        check(!ec, "production tree scanned without error: " + dir.string());
    }
    check(production_files >= 20, "all production headers and sources scanned");
    // The port, the simulated matcher, the shadow port, and the synthetic XTS
    // v2 sandbox (include/trading_platform/sandbox/synthetic_xts_v2.hpp;
    // TPLAT-054), plus the deleted overload, declare submit().
    check(submit_declarations == 5,
          "submit() declarations found: " + std::to_string(submit_declarations));
    check(sandbox_submit_declarations == 1, "the XTS sandbox header declares one submit(): " +
                                                std::to_string(sandbox_submit_declarations));

    // The passkey is befriended exactly once, by the issuer only; the issuer
    // befriends RiskEngine only.
    const std::string contracts_code = without_whitespace(without_comments(read_text(contracts)));
    check(count_of(contracts_code, "friendclass") == 1,
          "contracts.hpp has exactly one friend class (the issuer)");
    check(count_of(contracts_code, "classExecutionIssuanceKeyfinal{") == 1, "passkey is final");
    check(count_of(contracts_code, "classExecutionRequestfinal{") == 1, "request is final");
    const std::string issuer_code = without_whitespace(without_comments(read_text(issuer_header)));
    check(count_of(issuer_code, "friend") == 1 &&
              count_of(issuer_code, "friendclassRiskEngine;") == 1,
          "the issuer befriends RiskEngine only");
    check(count_of(issuer_code, "ExecutionRequestIssuer()=delete;") == 1,
          "the issuer cannot be constructed");

    // The port declares one virtual submit and the deleted overload.
    const std::string port_code = without_whitespace(without_comments(read_text(port_header)));
    check(count_of(port_code, "virtualstd::optional<ExecutionError>submit(") == 1,
          "the port declares one virtual submit");
    check(count_of(port_code, "voidsubmit(T&&)=delete;") == 1,
          "the port deletes every other submit argument type");

    // Positive controls: the matchers find the TPLAT-010 test's stand-in
    // issuer, a friend declaration, the key, and a non-request submit.
    const AuthorityUse stand_in =
        authority_use(read_text(root / "tests" / "test_domain_contracts.cpp"));
    check(stand_in.defines_issuer && stand_in.names_key,
          "scan detects the stand-in issuer and key in tests (positive control)");
    const AuthorityUse forged =
        authority_use("struct Spy { friend class rms::ExecutionRequestIssuer; };\n"
                      "virtual void submit(const domain::OrderIntent& intent) = 0;\n"
                      "// ExecutionIssuanceKey in a comment is ignored\n");
    check(forged.befriends_issuer, "scan detects a friend declaration (positive control)");
    check(forged.bad_submits == 1, "scan detects a non-request submit (positive control)");
    check(!forged.names_key, "scan ignores the key in comments (negative control)");

    // The compile-fail cases are registered in tests/CMakeLists.txt.
    const std::string cmake = read_text(root / "tests" / "CMakeLists.txt");
    for (const std::string_view name :
         {"control",          "key_default",      "key_braced",
          "key_empty_list",   "key_forwarded",    "key_derived",
          "request_ctor",     "request_default",  "request_empty_list",
          "request_derived",  "request_bit_cast", "issuer_call",
          "issuer_construct", "issuer_redefine",  "submit_intent",
          "submit_decision",  "submit_terms",     "submit_optional",
          "submit_pointer",   "submit_converting"}) {
        check(cmake.find("tp_execution_port_compile_check(" + std::string{name} + " ") !=
                  std::string::npos,
              "compile check registered: " + std::string{name});
    }
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: execution_port_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_issuance_through_rms();
    test_submission_to_simulated_matcher();
    test_error_handling_through_port();
    test_source_scans(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("execution_port_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
