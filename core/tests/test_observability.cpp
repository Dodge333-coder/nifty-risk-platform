// Unit and invariant tests for the observability plane (TPLAT-041): metric
// accumulation from every typed domain value and from journal records (typed
// and journal-decoded RMS decisions agree); every RejectionCode counted, with
// the code list read from rejection-taxonomy.md at run time; journal tailing,
// sequence anomalies, undecodable payloads, and read failures; alert dispatch
// and the fixed severity of every alert kind; the deterministic snapshot; the
// read-only property (compile-time: no write method, no request, no port, no
// mutable state machine; run time: the journal is unchanged after reading);
// and source scans (no ambient time, I/O, network, threads, asserts, or
// control-plane tokens). Self-contained and offline; no external test
// framework.
//
// Usage: observability_test <repository root>
// The repository root is used only to read rejection-taxonomy.md and to scan
// the sources. All decisions, events, states, and journals are synthetic and
// built in memory; the test writes no files. Checks are runtime code and are
// unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/memory_journal.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/observability/observability.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace a = trading_platform::audit;
namespace d = trading_platform::domain;
namespace obs = trading_platform::observability;

namespace {

using AT = d::AuditEventType;
using Cause = d::FailClosedCause;
using Code = d::RejectionCode;
using G = d::GlobalTradingState;
using K = obs::AlertKind;
using Sev = obs::AlertSeverity;
using C = obs::ObservabilityCollector;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// Journaled and exported numeric values never move.
static_assert(static_cast<int>(Sev::INFO) == 0 && static_cast<int>(Sev::WARNING) == 1 &&
              static_cast<int>(Sev::ERROR) == 2 && static_cast<int>(Sev::CRITICAL) == 3);
static_assert(obs::all_alert_kinds.size() == 16);
static_assert(obs::all_alert_severities.size() == obs::alert_severity_count);
static_assert(obs::rejection_code_count == 22);
static_assert(obs::audit_event_type_count == static_cast<std::size_t>(AT::CLOCK_REGRESSION) + 1);
static_assert(obs::label_of(AT::BLOCKED_BY_KILL_SWITCH) == "BLOCKED_BY_KILL_SWITCH");
static_assert(obs::label_of(AT::DUPLICATE_SUPPRESSED) == "DUPLICATE_SUPPRESSED");
static_assert(obs::label_of(AT::CLOCK_REGRESSION) == "CLOCK_REGRESSION");
static_assert(obs::label_of(static_cast<AT>(19)) == "UNDEFINED");
static_assert(obs::order_event_type_count ==
              static_cast<std::size_t>(d::OrderEventType::SEND_UNKNOWN) + 1);
static_assert(obs::market_event_type_count ==
              static_cast<std::size_t>(d::MarketEventType::BEST_ASK) + 1);

// One collector per stream: not copyable or movable, no default.
static_assert(!std::is_default_constructible_v<C>);
static_assert(!std::is_copy_constructible_v<C>);
static_assert(!std::is_copy_assignable_v<C>);
static_assert(!std::is_move_constructible_v<C>);

// Every observation takes a const reference (read-only) and is noexcept.
static_assert(
    std::is_same_v<decltype(static_cast<void (C::*)(const d::RiskDecision&) noexcept>(&C::observe)),
                   void (C::*)(const d::RiskDecision&) noexcept>);
static_assert(std::is_same_v<
              decltype(static_cast<void (C::*)(const d::TradingTransition&) noexcept>(&C::observe)),
              void (C::*)(const d::TradingTransition&) noexcept>);
static_assert(
    std::is_same_v<decltype(static_cast<void (C::*)(const d::OrderEvent&) noexcept>(&C::observe)),
                   void (C::*)(const d::OrderEvent&) noexcept>);
static_assert(
    std::is_same_v<decltype(static_cast<void (C::*)(const d::MarketEvent&) noexcept>(&C::observe)),
                   void (C::*)(const d::MarketEvent&) noexcept>);
static_assert(
    std::is_same_v<decltype(static_cast<void (C::*)(const d::MarketState&) noexcept>(&C::observe)),
                   void (C::*)(const d::MarketState&) noexcept>);
static_assert(
    std::is_same_v<
        decltype(static_cast<void (C::*)(const d::ReconciliationResult&) noexcept>(&C::observe)),
        void (C::*)(const d::ReconciliationResult&) noexcept>);
static_assert(std::is_same_v<decltype(&C::observe_emergency_record),
                             void (C::*)(d::AuditEventType, d::Timestamp) noexcept>);
static_assert(
    std::is_same_v<decltype(static_cast<void (C::*)(const a::JournalRecord&) noexcept>(&C::ingest)),
                   void (C::*)(const a::JournalRecord&) noexcept>);
static_assert(
    std::is_same_v<
        decltype(static_cast<void (C::*)(std::span<const a::JournalRecord>) noexcept>(&C::ingest)),
        void (C::*)(std::span<const a::JournalRecord>) noexcept>);
// The journal is reached only through the const reader port.
static_assert(
    std::is_same_v<decltype(&C::ingest_all), std::optional<a::JournalFailure> (C::*)(
                                                 const a::JournalReader&, d::Timestamp) noexcept>);
static_assert(std::is_same_v<decltype(&C::metrics), const obs::Metrics& (C::*)() const noexcept>);
static_assert(
    std::is_same_v<decltype(&C::snapshot), std::optional<std::string> (C::*)() const noexcept>);
static_assert(std::is_same_v<decltype(&obs::AlertSink::on_alert),
                             void (obs::AlertSink::*)(const obs::Alert&) noexcept>);
static_assert(noexcept(std::declval<const obs::Metrics&>().kill_switch_records()));
static_assert(std::is_nothrow_constructible_v<C, obs::ObservabilityConfig, obs::AlertSink*>);

// No write path to the control plane (exit criterion). Negative controls:
// none of these calls exists on the collector.
template <typename T>
concept submits = requires(T& t, const d::ExecutionRequest& r) { t.submit(r); };
template <typename T>
concept cancels = requires(T& t) { t.request_cancel(d::OrderId{1}); } || requires(T& t) {
    t.cancel(d::OrderId{1});
} || requires(T& t) { t.request_cancels(); };
template <typename T>
concept appends = requires(T& t, const a::JournalEntry& e) { t.append(e); };
template <typename T>
concept applies_trading = requires(T& t, const d::TradingInput& i) { t.apply(i); };
template <typename T>
concept mutates_machine = requires(T& t) { t.observe(std::declval<d::TradingStateMachine&>()); } ||
                          requires(T& t) { t.halt(); } || requires(T& t) { t.enable(); } ||
                          requires(T& t) { t.reset(); } || requires(T& t) { t.activate(); };
template <typename T>
concept takes_writer = requires(T& t, a::JournalWriter& w) { t.ingest_all(w, d::Timestamp{0}); } ||
                       requires(T& t, a::JournalWriter& w) { t.ingest(w); };
template <typename T>
concept issues = requires(T& t) { t.issue(); } || requires(T& t) { t.send(); } ||
                 requires(T& t) { t.dispatch(); } || requires(T& t) { t.write(); };

static_assert(!submits<C> && !cancels<C> && !appends<C> && !applies_trading<C>);
static_assert(!mutates_machine<C> && !takes_writer<C> && !issues<C>);
static_assert(!submits<obs::AlertSink> && !appends<obs::AlertSink> &&
              !applies_trading<obs::AlertSink>);
static_assert(!submits<obs::RecordingAlertSink> && !appends<obs::RecordingAlertSink>);
// Positive controls: the concepts do detect the control-plane calls.
static_assert(appends<a::MemoryJournal>);
static_assert(applies_trading<d::TradingStateMachine>);
// Nothing here can make an ExecutionRequest.
static_assert(!std::is_constructible_v<d::ExecutionRequest, const d::RiskDecision&>);
static_assert(!std::is_constructible_v<d::ExecutionRequest, const obs::Metrics&>);
static_assert(!std::is_constructible_v<d::ExecutionRequest, C&>);
static_assert(!std::is_default_constructible_v<d::ExecutionRequest>);

// Fixed severities (gate: HALTED/DISABLED/mismatch CRITICAL; staleness
// WARNING/ERROR).
static_assert(obs::severity_of(K::TRADING_HALTED) == Sev::CRITICAL);
static_assert(obs::severity_of(K::TRADING_DISABLED) == Sev::CRITICAL);
static_assert(obs::severity_of(K::RECONCILIATION_MISMATCH) == Sev::CRITICAL);
static_assert(obs::severity_of(K::MARKET_DATA_STALE_WARNING) == Sev::WARNING);
static_assert(obs::severity_of(K::MARKET_DATA_STALE_ERROR) == Sev::ERROR);
static_assert(obs::severity_of(static_cast<K>(200)) == Sev::CRITICAL);

// Config rules.
static_assert(!obs::ObservabilityConfig::create(d::Duration{0}, d::Duration{1}));
static_assert(!obs::ObservabilityConfig::create(d::Duration{-1}, d::Duration{1}));
static_assert(!obs::ObservabilityConfig::create(d::Duration{5}, d::Duration{4}));
static_assert(obs::ObservabilityConfig::create(d::Duration{5}, d::Duration{5}));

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

template <typename T> const T& must(const d::Result<T>& r, std::string_view what)
{
    if (!r.has_value()) {
        std::fprintf(stderr, "FATAL: fixture %.*s failed\n", static_cast<int>(what.size()),
                     what.data());
        std::exit(1);
    }
    return r.value();
}

// ---------------------------------------------------------------------------
// Fixtures (synthetic data only; no real limits, accounts, or venues)
// ---------------------------------------------------------------------------

constexpr std::int64_t base_ns = 1'700'000'000'000'000'000;
constexpr std::int64_t second_ns = 1'000'000'000;

d::Timestamp at(std::int64_t offset_ns) { return d::Timestamp{base_ns + offset_ns}; }

std::uint64_t g_contract_id = 0;

d::ContractHeader header(std::uint64_t producer, std::uint64_t sequence, d::Timestamp when)
{
    ++g_contract_id;
    return must(d::ContractHeader::create(d::ContractId{g_contract_id}, d::ProducerId{producer},
                                          d::SequenceNumber{sequence}, when),
                "header");
}

obs::ObservabilityConfig config()
{
    // Warning above 2 s, error above 5 s.
    return *obs::ObservabilityConfig::create(d::Duration{2 * second_ns},
                                             d::Duration{5 * second_ns});
}

d::OrderIntent intent(std::uint64_t id)
{
    const auto terms =
        must(d::OrderTerms::create(d::InstrumentId{7}, d::StrategyId{3}, d::Side::BUY,
                                   d::Quantity{10}, d::OrderType::LIMIT,
                                   d::Price::from_units(1'000'000), d::TimeInForce::DAY),
             "terms");
    return must(d::OrderIntent::create(header(2, id, at(0)), d::IntentId{id}, terms), "intent");
}

d::ConfigRecord config_record()
{
    d::Sha256Digest::Bytes bytes{};
    bytes[0] = 0xAB;
    return d::ConfigRecord{*d::ConfigVersion::create("synthetic-v1"), d::Sha256Digest{bytes}};
}

d::RiskDecision approved(std::uint64_t id)
{
    return must(d::RiskDecision::approve(header(5, id, at(10)), d::RiskDecisionId{id}, intent(id),
                                         config_record(), at(10), at(10 + second_ns)),
                "approve");
}

d::RiskDecision rejected(std::uint64_t id, Code primary, std::vector<Code> secondary)
{
    return must(d::RiskDecision::reject(header(5, id, at(10)), d::RiskDecisionId{id}, intent(id),
                                        primary, std::move(secondary), config_record(), at(10)),
                "reject");
}

// The decisions used by the RMS tests: two approvals, then one rejection per
// code (primary) with the next code as its single secondary code.
std::vector<d::RiskDecision> decision_set()
{
    std::vector<d::RiskDecision> out;
    out.push_back(approved(1));
    out.push_back(approved(2));
    std::uint64_t id = 3;
    for (std::size_t i = 0; i < d::all_rejection_codes.size(); ++i) {
        const Code primary = d::all_rejection_codes[i];
        const Code next = d::all_rejection_codes[(i + 1) % d::all_rejection_codes.size()];
        out.push_back(rejected(id++, primary, {next}));
    }
    return out;
}

d::OrderEvent order_event(d::OrderEventType type, std::uint64_t order)
{
    const bool fill = d::is_fill(type);
    return must(d::OrderEvent::create(header(6, order, at(20)), d::OrderId{order}, std::nullopt,
                                      type, d::Quantity{fill ? 5 : 0},
                                      fill ? std::optional<d::Price>{d::Price::from_units(10'000)}
                                           : std::nullopt,
                                      at(20)),
                "order event");
}

d::MarketEvent market_event(std::uint64_t producer, std::uint64_t instrument,
                            d::MarketEventType type, std::int64_t price_units,
                            std::uint64_t sequence)
{
    return must(d::MarketEvent::create(
                    header(producer, sequence, at(30)), d::InstrumentId{instrument}, type,
                    d::Price::from_units(price_units), d::Quantity{1}, at(29),
                    at(30 + static_cast<std::int64_t>(sequence)), d::SequenceNumber{sequence}),
                "market event");
}

d::MarketState market_state(std::int64_t age_ns, d::MarketValidity validity)
{
    return must(d::MarketState::create(header(8, 1, at(40)), d::InstrumentId{7},
                                       d::Price::from_units(10'000), at(40), d::Duration{age_ns},
                                       validity),
                "market state");
}

constexpr d::MarketValidity all_valid{true, true, true};

d::ReconciliationResult reconciliation(bool match, std::size_t discrepancies)
{
    std::vector<d::Discrepancy> details;
    for (std::size_t i = 0; i < discrepancies; ++i) {
        details.push_back(d::Discrepancy{d::InstrumentId{7}, d::DiscrepancyKind::POSITION_MISMATCH,
                                         d::Quantity{1}, d::Quantity{2}});
    }
    return must(d::ReconciliationResult::create(
                    header(9, 1, at(50)),
                    match ? d::ReconciliationStatus::MATCH : d::ReconciliationStatus::MISMATCH,
                    std::move(details), d::ProducerId{10}, d::ProducerId{11}, at(50)),
                "reconciliation");
}

d::TradingTransition
transition(G from, G to, d::TradingInput input,
           d::TradingTransitionOutcome outcome = d::TradingTransitionOutcome::APPLIED,
           std::optional<d::TradingInvalidReason> reason = std::nullopt)
{
    return d::TradingTransition{from, to, input, outcome, reason, false};
}

std::size_t count_kind(const obs::RecordingAlertSink& sink, K kind)
{
    std::size_t n = 0;
    for (const obs::Alert& alert : sink.alerts()) {
        n += alert.kind == kind ? 1u : 0u;
    }
    return n;
}

bool every_alert_has_fixed_severity(const obs::RecordingAlertSink& sink)
{
    for (const obs::Alert& alert : sink.alerts()) {
        if (alert.severity != obs::severity_of(alert.kind)) {
            return false;
        }
    }
    return true;
}

// Alerts per severity as counted by the sink.
std::array<std::uint64_t, 4> severities_of(const obs::RecordingAlertSink& sink)
{
    std::array<std::uint64_t, 4> out{};
    for (const obs::Alert& alert : sink.alerts()) {
        ++out[static_cast<std::size_t>(alert.severity)];
    }
    return out;
}

a::JournalEntry entry(AT type, std::int64_t offset_ns, std::vector<std::uint8_t> payload = {1})
{
    return a::JournalEntry{at(offset_ns), d::ProducerId{4}, type, std::move(payload)};
}

void append_ok(a::MemoryJournal& journal, const a::JournalEntry& e, std::string_view what)
{
    const auto r = journal.append(e);
    if (!r.has_value()) {
        std::fprintf(stderr, "FATAL: append %.*s failed\n", static_cast<int>(what.size()),
                     what.data());
        std::exit(1);
    }
}

a::JournalRecord record(std::uint64_t sequence, AT type, std::vector<std::uint8_t> payload = {1})
{
    return a::JournalRecord{d::SequenceNumber{sequence},
                            at(static_cast<std::int64_t>(sequence)),
                            d::ProducerId{4},
                            type,
                            std::move(payload),
                            d::Sha256Digest::zero(),
                            d::Sha256Digest::zero()};
}

class FailingReader final : public a::JournalReader {
  public:
    a::JournalResult<std::vector<a::JournalRecord>> read_all() const noexcept override
    {
        return a::JournalFailure{a::JournalError::CORRUPTED_CHAIN, 3, 140};
    }
};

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
// Tests
// ---------------------------------------------------------------------------

void test_initial_state()
{
    obs::RecordingAlertSink sink;
    const C c{config(), &sink};
    check(c.metrics() == obs::Metrics{}, "new collector: all counters zero");
    check(!c.metrics().current_trading_state && !c.metrics().journal_last_sequence,
          "new collector: no current state, no journal sequence");
    check(sink.alerts().empty(), "new collector: no alerts");
    const auto text = c.snapshot();
    check(text.has_value() && contains(*text, "tp_trading_state_current{state=\"NONE\"} 1\n"),
          "new collector: snapshot shows no current state");
}

// The taxonomy's code list (rejection-taxonomy.md section 2) is the enum.
void test_taxonomy_matches(const std::filesystem::path& root)
{
    const std::string text = read_text(root / "docs" / "risk" / "rejection-taxonomy.md");
    std::vector<std::string> codes;
    std::istringstream lines{text};
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("| `RMS_", 0) == 0) {
            const std::size_t end = line.find('`', 3);
            if (end != std::string::npos) {
                codes.push_back(line.substr(3, end - 3));
            }
        }
    }
    check(codes.size() == obs::rejection_code_count, "taxonomy lists 22 codes");
    for (std::size_t i = 0; i < codes.size() && i < d::all_rejection_codes.size(); ++i) {
        check(codes[i] == d::to_string(d::all_rejection_codes[i]),
              "taxonomy code " + std::to_string(i) + " is " + codes[i]);
    }
}

void test_risk_decisions_typed()
{
    obs::RecordingAlertSink sink;
    C c{config(), &sink};
    const auto decisions = decision_set();
    for (const auto& decision : decisions) {
        c.observe(decision);
    }
    const obs::Metrics& m = c.metrics();
    check(m.intent_evaluations == decisions.size(), "typed: every decision is one evaluation");
    check(m.approvals == 2, "typed: two approvals");
    check(m.rejections == obs::rejection_code_count, "typed: one rejection per code");
    check(m.approvals + m.rejections == m.intent_evaluations, "typed: evaluations add up");
    for (const Code code : d::all_rejection_codes) {
        const auto i = static_cast<std::size_t>(code);
        const std::string name{d::to_string(code)};
        check(m.rejections_by_primary_code[i] == 1, "typed: primary " + name + " counted once");
        check(m.rejections_by_secondary_code[i] == 1, "typed: secondary " + name + " counted once");
    }
    // A decision with several secondary codes.
    c.observe(rejected(100, Code::RMS_MARGIN,
                       {Code::RMS_ORDER_RATE, Code::RMS_DAILY_LOSS, Code::RMS_KILL_SWITCH}));
    check(c.metrics().rejections_by_primary_code[static_cast<std::size_t>(Code::RMS_MARGIN)] == 2,
          "typed: second RMS_MARGIN primary");
    check(
        c.metrics().rejections_by_secondary_code[static_cast<std::size_t>(Code::RMS_KILL_SWITCH)] ==
            2,
        "typed: RMS_KILL_SWITCH secondary counted again");
    check(c.metrics().rejections_by_secondary_code[static_cast<std::size_t>(Code::RMS_MARGIN)] == 1,
          "typed: a primary is not counted as secondary");
    check(sink.alerts().empty(), "typed decisions raise no alert");
}

void test_risk_decisions_from_journal()
{
    const auto decisions = decision_set();
    a::MemoryJournal journal;
    std::uint64_t client = 900;
    for (const auto& decision : decisions) {
        const std::optional<d::OrderId> id =
            decision.is_approved() ? std::optional<d::OrderId>{d::OrderId{client++}} : std::nullopt;
        const auto e = a::risk_decision_entry(decision, id);
        check(e.has_value(), "risk_decision_entry encodes");
        if (e.has_value()) {
            append_ok(journal, e.value(), "risk decision");
        }
    }
    C typed{config()};
    for (const auto& decision : decisions) {
        typed.observe(decision);
    }
    obs::RecordingAlertSink sink;
    C fromj{config(), &sink};
    const auto before = journal.bytes();
    const auto head = journal.head();
    check(!fromj.ingest_all(journal, at(0)).has_value(), "journal: read succeeds");
    const obs::Metrics& m = fromj.metrics();
    const obs::Metrics& t = typed.metrics();
    check(m.intent_evaluations == t.intent_evaluations && m.approvals == t.approvals &&
              m.rejections == t.rejections &&
              m.rejections_by_primary_code == t.rejections_by_primary_code &&
              m.rejections_by_secondary_code == t.rejections_by_secondary_code,
          "journal-decoded decisions count the same as typed ones");
    check(m.journal_records == decisions.size(), "journal: every record counted");
    check(m.journal_records_by_type[static_cast<std::size_t>(AT::RISK_DECISION)] ==
              decisions.size(),
          "journal: records by type");
    check(m.journal_last_sequence == decisions.size(), "journal: last sequence");
    check(m.journal_sequence_anomalies == 0 && sink.alerts().empty(),
          "journal: a verified journal has no anomaly");
    // Read-only: reading changed nothing in the journal.
    check(journal.bytes() == before && journal.head() == head && !journal.halted(),
          "journal unchanged after ingest_all");

    // Tailing: a second read counts nothing again; new records are added.
    check(!fromj.ingest_all(journal, at(0)).has_value(), "journal: second read succeeds");
    check(fromj.metrics().journal_records == decisions.size() &&
              fromj.metrics().intent_evaluations == decisions.size(),
          "journal: a repeated read counts nothing twice");
    check(fromj.metrics().journal_sequence_anomalies == 0 && sink.alerts().empty(),
          "journal: a repeated read is not an anomaly");
    append_ok(journal, entry(AT::ALERT, 100), "alert");
    append_ok(journal, entry(AT::OPERATOR_ACTION, 101), "operator action");
    append_ok(journal, entry(AT::OPERATOR_ACTION, 101), "operator action");
    append_ok(journal, entry(AT::TRADING_STATE_TRANSITION, 102), "transition");
    append_ok(journal, entry(AT::TRADING_STATE_TRANSITION, 103), "transition");
    append_ok(journal, entry(AT::ORDER_EVENT, 104), "order event");
    append_ok(journal, entry(AT::RECONCILIATION_RESULT, 105), "reconciliation");
    check(!fromj.ingest_all(journal, at(0)).has_value(), "journal: tail read succeeds");
    const obs::Metrics& m2 = fromj.metrics();
    check(m2.journal_records == decisions.size() + 7, "journal: tail adds seven records");
    check(m2.kill_switch_records() == 5, "journal: kill-switch records counted by type");
    check(m2.journal_records_by_type[static_cast<std::size_t>(AT::ORDER_EVENT)] == 1 &&
              m2.journal_records_by_type[static_cast<std::size_t>(AT::RECONCILIATION_RESULT)] == 1,
          "journal: other types counted by type");
    check(m2.intent_evaluations == decisions.size(), "journal: non-decision records not decoded");
}

void test_journal_anomalies()
{
    obs::RecordingAlertSink sink;
    C c{config(), &sink};
    // First record not 1, then a gap, a regression, a repeat, an undefined
    // type, and an undecodable RISK_DECISION payload.
    const std::vector<a::JournalRecord> records{
        record(2, AT::MARKET_EVENT),
        record(3, AT::MARKET_EVENT),
        record(5, AT::ORDER_EVENT),
        record(4, AT::ORDER_EVENT),
        record(5, AT::ORDER_EVENT),
        record(6, static_cast<AT>(99)),
        record(7, AT::RISK_DECISION, {0xFF, 0x00}),
    };
    c.ingest(records);
    const obs::Metrics& m = c.metrics();
    check(m.journal_sequence_anomalies == 4, "anomalies: first, gap, regression, repeat");
    check(m.journal_records == 5, "anomalies: regressed and repeated records not counted");
    check(m.journal_last_sequence == 7, "anomalies: last sequence");
    check(m.journal_records_undefined_type == 1, "anomalies: undefined type counted");
    check(m.journal_risk_decisions_undecodable == 1, "anomalies: bad decision payload counted");
    check(m.intent_evaluations == 0, "anomalies: bad payload is not an evaluation");
    check(count_kind(sink, K::JOURNAL_SEQUENCE_ANOMALY) == 4 &&
              count_kind(sink, K::JOURNAL_RECORD_UNDECODABLE) == 2,
          "anomalies: alerts raised");
    check(sink.alerts().size() == 6 && every_alert_has_fixed_severity(sink),
          "anomalies: six alerts with fixed severities");
    if (sink.alerts().size() == 6) {
        check(sink.alerts()[0].value == 2 && sink.alerts()[0].at == at(2) &&
                  sink.alerts()[0].severity == Sev::CRITICAL,
              "anomalies: first alert carries the record's sequence and time");
        check(sink.alerts()[3].value == 5, "anomalies: repeat alert carries its sequence");
    }

    // Read failure: counted, CRITICAL, at the caller's time, nothing ingested.
    obs::RecordingAlertSink sink2;
    C c2{config(), &sink2};
    const FailingReader reader{};
    const auto failure = c2.ingest_all(reader, at(77));
    check(failure.has_value() && failure->error == a::JournalError::CORRUPTED_CHAIN &&
              failure->record_number == 3,
          "read failure returned");
    check(c2.metrics().journal_read_failures == 1 && c2.metrics().journal_records == 0,
          "read failure counted; nothing ingested");
    check(sink2.alerts().size() == 1 && sink2.alerts()[0].kind == K::JOURNAL_READ_FAILED &&
              sink2.alerts()[0].severity == Sev::CRITICAL && sink2.alerts()[0].at == at(77) &&
              sink2.alerts()[0].value == 3,
          "read failure alert");
}

void test_order_events()
{
    obs::RecordingAlertSink sink;
    C c{config(), &sink};
    std::uint64_t order = 1;
    for (const auto type : obs::all_order_event_types) {
        c.observe(order_event(type, order++));
    }
    c.observe(order_event(d::OrderEventType::PARTIAL_FILL, order++));
    const obs::Metrics& m = c.metrics();
    for (const auto type : obs::all_order_event_types) {
        const std::uint64_t want = type == d::OrderEventType::PARTIAL_FILL ? 2 : 1;
        check(m.order_events_by_type[static_cast<std::size_t>(type)] == want,
              "order events: " + std::string{obs::label_of(type)});
    }
    check(sink.alerts().size() == 1 && sink.alerts()[0].kind == K::ORDER_STATE_UNKNOWN &&
              sink.alerts()[0].severity == Sev::ERROR && sink.alerts()[0].value == 8,
          "order events: SEND_UNKNOWN raises ERROR with the client order ID");
    // An undefined (non-fill) type.
    c.observe(order_event(static_cast<d::OrderEventType>(42), 50));
    check(c.metrics().order_events_undefined == 1, "order events: undefined type counted");
}

void test_market_events()
{
    obs::RecordingAlertSink sink;
    C c{config(), &sink};
    using MT = d::MarketEventType;
    // Producer 20, instrument 7: in sequence, then a normal book.
    c.observe(market_event(20, 7, MT::TRADE, 10'000, 1));
    c.observe(market_event(20, 7, MT::BEST_BID, 9'900, 2));
    c.observe(market_event(20, 7, MT::BEST_ASK, 10'100, 3));
    check(sink.alerts().empty(), "market: normal book, no alert");
    // Locked book (bid == ask) counts as crossed.
    c.observe(market_event(20, 7, MT::BEST_BID, 10'100, 4));
    // Crossed (bid > ask).
    c.observe(market_event(20, 7, MT::BEST_BID, 10'200, 5));
    // Uncross.
    c.observe(market_event(20, 7, MT::BEST_ASK, 10'300, 6));
    check(c.metrics().market_book_crossed == 2, "market: locked and crossed books counted");
    // A gap (6 -> 9), then a regression (8) and a repeat (9) that must not
    // change the book.
    c.observe(market_event(20, 7, MT::TRADE, 10'000, 9));
    c.observe(market_event(20, 7, MT::BEST_ASK, 1, 8));
    c.observe(market_event(20, 7, MT::BEST_ASK, 1, 9));
    check(c.metrics().market_sequence_gaps == 1 && c.metrics().market_sequence_regressions == 2,
          "market: one gap, two regressions");
    check(c.metrics().market_book_crossed == 2,
          "market: a regressed event does not touch the book");
    // A second producer has its own sequence; a second instrument its own book.
    c.observe(market_event(21, 8, MT::BEST_ASK, 5'000, 1));
    c.observe(market_event(21, 8, MT::BEST_BID, 4'000, 2));
    check(c.metrics().market_sequence_gaps == 1 && c.metrics().market_book_crossed == 2,
          "market: producers and instruments are independent");
    const obs::Metrics& m = c.metrics();
    check(m.market_events_by_type[0] == 2 && m.market_events_by_type[1] == 4 &&
              m.market_events_by_type[2] == 5,
          "market: events by type");
    check(count_kind(sink, K::MARKET_BOOK_CROSSED) == 2 &&
              count_kind(sink, K::MARKET_SEQUENCE_ANOMALY) == 3 && sink.alerts().size() == 5,
          "market: alerts raised");
    check(every_alert_has_fixed_severity(sink) && sink.alerts()[0].severity == Sev::WARNING,
          "market: crossed book is WARNING");
    check(sink.alerts()[0].instrument == d::InstrumentId{7}, "market: alert names the instrument");
    c.observe(must(d::MarketEvent::create(header(20, 99, at(0)), d::InstrumentId{7},
                                          static_cast<MT>(9), d::Price::from_units(1),
                                          d::Quantity{1}, at(0), at(0), d::SequenceNumber{99}),
                   "undefined market type"));
    check(c.metrics().market_events_undefined == 1, "market: undefined type counted");
}

void test_market_states()
{
    obs::RecordingAlertSink sink;
    C c{config(), &sink};
    c.observe(market_state(0, all_valid));
    c.observe(market_state(2 * second_ns, all_valid));      // == warning: not stale.
    c.observe(market_state(2 * second_ns + 1, all_valid));  // WARNING.
    c.observe(market_state(5 * second_ns, all_valid));      // WARNING (== error).
    c.observe(market_state(5 * second_ns + 1, all_valid));  // ERROR.
    const obs::Metrics& m = c.metrics();
    check(m.market_states == 5, "states: counted");
    check(m.market_stale_warning == 2 && m.market_stale_error == 1,
          "states: staleness uses age > threshold");
    check(sink.alerts().size() == 3 && sink.alerts()[0].kind == K::MARKET_DATA_STALE_WARNING &&
              sink.alerts()[0].severity == Sev::WARNING &&
              sink.alerts()[0].value == 2 * second_ns + 1 &&
              sink.alerts()[2].kind == K::MARKET_DATA_STALE_ERROR &&
              sink.alerts()[2].severity == Sev::ERROR && sink.alerts()[2].at == at(40),
          "states: staleness alerts are WARNING then ERROR with the age");
    c.observe(market_state(0, d::MarketValidity{false, true, true}));
    c.observe(market_state(0, d::MarketValidity{true, false, true}));
    c.observe(market_state(0, d::MarketValidity{true, true, false}));
    check(c.metrics().market_states_invalid == 2 && c.metrics().market_states_crossed == 1,
          "states: invalid and crossed states counted");
    check(count_kind(sink, K::MARKET_DATA_INVALID) == 2 &&
              count_kind(sink, K::MARKET_BOOK_CROSSED) == 1 && every_alert_has_fixed_severity(sink),
          "states: invalid alerts");
}

void test_reconciliation()
{
    obs::RecordingAlertSink sink;
    C c{config(), &sink};
    c.observe(reconciliation(true, 0));
    c.observe(reconciliation(true, 0));
    c.observe(reconciliation(false, 2));
    const obs::Metrics& m = c.metrics();
    check(m.reconciliations_by_status[0] == 2 && m.reconciliations_by_status[1] == 1,
          "reconciliation: MATCH and MISMATCH counted");
    check(m.reconciliation_discrepancies == 2, "reconciliation: discrepancies summed");
    check(sink.alerts().size() == 1 && sink.alerts()[0].kind == K::RECONCILIATION_MISMATCH &&
              sink.alerts()[0].severity == Sev::CRITICAL && sink.alerts()[0].value == 2 &&
              sink.alerts()[0].at == at(50),
          "reconciliation: MISMATCH is CRITICAL");
}

void test_trading_transitions()
{
    obs::RecordingAlertSink sink;
    C c{config(), &sink};
    using TE = d::TradingEvent;
    const d::OperatorId op{1};
    // A real machine through the table to PAPER, then a fail-closed trigger.
    auto machine = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0));
    const std::vector<d::TradingInput> path{
        d::TradingInput::signal(TE::CONFIG_LOADED, at(1)),
        d::TradingInput::signal(TE::SELF_TESTS_PASSED, at(2)),
        d::TradingInput::signal(TE::WARMUP_COMPLETE, at(3)),
        d::TradingInput::signal(TE::RECONCILIATION_MATCH, at(4)),
        d::TradingInput::mode_request(TE::HUMAN_ENABLE, op, G::PAPER, at(5)),
        d::TradingInput::trigger(Cause::RECONCILIATION_MISMATCH, at(6)),
    };
    for (const auto& input : path) {
        c.observe(machine.apply(input));
    }
    check(machine.state() == G::HALTED, "transitions: fixture machine reached HALTED");
    const obs::Metrics& m = c.metrics();
    check(m.trading_transitions == path.size() && m.trading_transitions_invalid == 0,
          "transitions: counted, none invalid");
    check(m.current_trading_state == G::HALTED, "transitions: current state view");
    check(m.trading_entries_by_state[static_cast<std::size_t>(G::PAPER)] == 1 &&
              m.trading_entries_by_state[static_cast<std::size_t>(G::HALTED)] == 1,
          "transitions: entries by state");
    check(
        m.fail_closed_triggers_by_cause[static_cast<std::size_t>(Cause::RECONCILIATION_MISMATCH)] ==
            1,
        "transitions: trigger cause counted");
    check(!sink.alerts().empty() && sink.alerts().back().kind == K::TRADING_HALTED &&
              sink.alerts().back().severity == Sev::CRITICAL &&
              sink.alerts().back().cause == Cause::RECONCILIATION_MISMATCH &&
              sink.alerts().back().trading_state == G::HALTED && sink.alerts().back().at == at(6),
          "transitions: HALTED is CRITICAL with its cause");
    // RECONCILING -> RECONCILING on MATCH is not a state change.
    check(count_kind(sink, K::TRADING_STATE_CHANGED) == 4, "transitions: INFO on state changes");

    // DISABLED and an invalid input.
    auto boot = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, at(0));
    c.observe(boot.apply(d::TradingInput::signal(TE::HUMAN_ENABLE, at(10))));  // Malformed.
    check(boot.state() == G::DISABLED, "transitions: malformed input in BOOT disables");
    check(c.metrics().trading_transitions_invalid == 1, "transitions: invalid counted");
    check(count_kind(sink, K::TRADING_TRANSITION_INVALID) == 1 &&
              count_kind(sink, K::TRADING_DISABLED) == 1,
          "transitions: invalid and DISABLED alerts");
    check(c.metrics().current_trading_state == G::DISABLED, "transitions: current is DISABLED");

    // Every fail-closed cause is counted.
    for (const Cause cause : d::all_fail_closed_causes) {
        c.observe(transition(G::PAPER, G::HALTED, d::TradingInput::trigger(cause, at(20))));
    }
    for (const Cause cause : d::all_fail_closed_causes) {
        const std::uint64_t want = cause == Cause::RECONCILIATION_MISMATCH ? 2 : 1;
        check(c.metrics().fail_closed_triggers_by_cause[static_cast<std::size_t>(cause)] == want,
              "transitions: cause " + std::string{d::to_string(cause)});
    }

    // A future mode (the type allows it; the machine never produces it) and
    // an undefined state.
    const std::size_t before = sink.alerts().size();
    c.observe(
        transition(G::PAPER, G::LIVE,
                   d::TradingInput::mode_request(TE::OPERATOR_MODE_CHANGE, op, G::LIVE, at(30))));
    check(sink.alerts().size() == before + 2 &&
              sink.alerts()[before].kind == K::FUTURE_MODE_OBSERVED &&
              sink.alerts()[before].severity == Sev::CRITICAL,
          "transitions: a future mode is CRITICAL");
    c.observe(transition(G::PAPER, static_cast<G>(77),
                         d::TradingInput::signal(TE::REPLAY_COMPLETE, at(31))));
    check(c.metrics().trading_states_undefined == 1 && c.metrics().current_trading_state == G::LIVE,
          "transitions: an undefined state is counted and not shown as current");
    check(every_alert_has_fixed_severity(sink), "transitions: fixed severities");
}

void test_emergency_and_severity_counts()
{
    obs::RecordingAlertSink sink;
    C c{config(), &sink};
    c.observe_emergency_record(AT::TRADING_STATE_TRANSITION, at(60));
    c.observe_emergency_record(AT::ALERT, at(61));
    check(c.metrics().emergency_records == 2, "emergency: counted");
    check(sink.alerts().size() == 2 && sink.alerts()[0].kind == K::EMERGENCY_RECORD &&
              sink.alerts()[0].severity == Sev::CRITICAL &&
              sink.alerts()[0].value == static_cast<std::int64_t>(AT::TRADING_STATE_TRANSITION) &&
              sink.alerts()[1].at == at(61),
          "emergency: CRITICAL alert with the record type");

    // Without a sink, alerts are still counted.
    C silent{config()};
    silent.observe(reconciliation(false, 1));
    silent.observe(market_state(6 * second_ns, all_valid));
    check(silent.metrics().alerts_by_severity[3] == 1 &&
              silent.metrics().alerts_by_severity[2] == 1,
          "no sink: alerts counted by severity");

    // The severity of every kind, from an independent table.
    const std::array<std::pair<K, Sev>, 16> table{{
        {K::TRADING_STATE_CHANGED, Sev::INFO},
        {K::TRADING_HALTED, Sev::CRITICAL},
        {K::TRADING_DISABLED, Sev::CRITICAL},
        {K::TRADING_TRANSITION_INVALID, Sev::CRITICAL},
        {K::FUTURE_MODE_OBSERVED, Sev::CRITICAL},
        {K::RECONCILIATION_MISMATCH, Sev::CRITICAL},
        {K::MARKET_DATA_STALE_WARNING, Sev::WARNING},
        {K::MARKET_DATA_STALE_ERROR, Sev::ERROR},
        {K::MARKET_DATA_INVALID, Sev::ERROR},
        {K::MARKET_BOOK_CROSSED, Sev::WARNING},
        {K::MARKET_SEQUENCE_ANOMALY, Sev::WARNING},
        {K::ORDER_STATE_UNKNOWN, Sev::ERROR},
        {K::JOURNAL_SEQUENCE_ANOMALY, Sev::CRITICAL},
        {K::JOURNAL_RECORD_UNDECODABLE, Sev::ERROR},
        {K::JOURNAL_READ_FAILED, Sev::CRITICAL},
        {K::EMERGENCY_RECORD, Sev::CRITICAL},
    }};
    for (std::size_t i = 0; i < table.size(); ++i) {
        check(obs::all_alert_kinds[i] == table[i].first &&
                  static_cast<std::size_t>(table[i].first) == i,
              "kind list order " + std::to_string(i));
        check(obs::severity_of(table[i].first) == table[i].second,
              "severity of " + std::string{obs::to_string(table[i].first)});
        check(obs::to_string(table[i].first) != "INVALID", "kind has a name");
    }
}

// Feeds one fixed mix of every input kind.
void feed_all(C& c, a::MemoryJournal& journal)
{
    for (const auto& decision : decision_set()) {
        c.observe(decision);
    }
    for (const auto type : obs::all_order_event_types) {
        c.observe(order_event(type, 1 + static_cast<std::uint64_t>(type)));
    }
    c.observe(market_event(20, 7, d::MarketEventType::BEST_BID, 10'200, 1));
    c.observe(market_event(20, 7, d::MarketEventType::BEST_ASK, 10'100, 3));
    c.observe(market_state(6 * second_ns, all_valid));
    c.observe(reconciliation(false, 3));
    c.observe(
        transition(G::PAPER, G::HALTED, d::TradingInput::trigger(Cause::KILL_SWITCH, at(70))));
    c.observe_emergency_record(AT::ALERT, at(71));
    check(!c.ingest_all(journal, at(72)).has_value(), "feed: journal read");
}

a::MemoryJournal sample_journal()
{
    a::MemoryJournal journal;
    const auto e =
        a::risk_decision_entry(rejected(500, Code::RMS_TIME_UNRELIABLE, {}), std::nullopt);
    if (e.has_value()) {
        append_ok(journal, e.value(), "sample decision");
    }
    // After the decision (at 10 ns), so the sample holds no backward step.
    append_ok(journal, entry(AT::ALERT, 11), "sample alert");
    append_ok(journal, entry(AT::OPERATOR_ACTION, 12), "sample operator action");
    return journal;
}

// A backward step in the journal (TPLAT-067): the writer's CLOCK_REGRESSION
// record is counted under its own type, the sequence has no anomaly, and the
// export carries its label.
void test_clock_regression_record()
{
    a::MemoryJournal journal;
    append_ok(journal, entry(AT::ALERT, 20), "regression: alert");
    append_ok(journal, entry(AT::OPERATOR_ACTION, 5), "regression: earlier operator action");
    C c{config()};
    check(!c.ingest_all(journal, at(30)).has_value(), "regression: journal read");
    const obs::Metrics& m = c.metrics();
    check(m.journal_records == 3 &&
              m.journal_records_by_type[static_cast<std::size_t>(AT::CLOCK_REGRESSION)] == 1 &&
              m.journal_records_by_type[static_cast<std::size_t>(AT::OPERATOR_ACTION)] == 1 &&
              m.journal_records_undefined_type == 0 && m.journal_sequence_anomalies == 0,
          "regression: the evidence record is counted under CLOCK_REGRESSION");
    const std::optional<std::string> text = c.snapshot();
    check(text && text->find("tp_journal_records_by_type_total{type=\"CLOCK_REGRESSION\"} 1\n") !=
                      std::string::npos,
          "regression: the export labels it");
}

void test_snapshot()
{
    a::MemoryJournal j1 = sample_journal();
    a::MemoryJournal j2 = sample_journal();
    obs::RecordingAlertSink s1;
    obs::RecordingAlertSink s2;
    C c1{config(), &s1};
    C c2{config(), &s2};
    feed_all(c1, j1);
    feed_all(c2, j2);
    const auto t1 = c1.snapshot();
    const auto t2 = c2.snapshot();
    check(t1.has_value() && t2.has_value(), "snapshot: produced");
    if (!t1 || !t2) {
        return;
    }
    check(*t1 == *t2, "snapshot: identical inputs give identical text");
    check(c1.metrics() == c2.metrics() && s1.alerts() == s2.alerts(),
          "snapshot: identical metrics and alerts");
    check(c1.snapshot() == t1, "snapshot: taking it twice gives the same text");

    // Fixed layout: one header line, then a known number of counter lines.
    std::size_t count = 0;
    bool well_formed = true;
    std::istringstream lines{*t1};
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("tp_", 0) == 0) {
            ++count;
            const std::size_t space = line.rfind(' ');
            well_formed = well_formed && space != std::string::npos && space + 1 < line.size() &&
                          line.find_first_not_of("0123456789", space + 1) == std::string::npos;
        } else {
            well_formed = well_formed && line == "# trading_platform observability snapshot v1";
        }
    }
    const std::size_t expected_lines =
        1 + 2 + 2 * obs::rejection_code_count + obs::order_event_type_count + 1 +
        obs::market_event_type_count + 1 + 3 + 1 + 2 + 2 + obs::reconciliation_status_count + 1 +
        3 + obs::trading_state_count + obs::fail_closed_cause_count + 1 + 1 +
        obs::audit_event_type_count + 1 + 1 + 1 + 1 + 1 + 1 + 1 + 4 + 1 + 1;
    check(count == expected_lines, "snapshot: " + std::to_string(count) + " counter lines, want " +
                                       std::to_string(expected_lines));
    check(well_formed, "snapshot: every line is `name{labels} count`");

    // Spot values (computed from the inputs above).
    for (const std::string_view want : {
             std::string_view{"tp_intent_evaluations_total 25\n"},
             std::string_view{"tp_risk_decisions_total{decision=\"APPROVED\"} 2\n"},
             std::string_view{"tp_risk_decisions_total{decision=\"REJECTED\"} 23\n"},
             std::string_view{
                 "tp_risk_rejections_total{code=\"RMS_TIME_UNRELIABLE\",role=\"primary\"} 2\n"},
             std::string_view{
                 "tp_risk_rejections_total{code=\"RMS_MARGIN\",role=\"secondary\"} 1\n"},
             std::string_view{"tp_order_events_total{type=\"SEND_UNKNOWN\"} 1\n"},
             std::string_view{"tp_market_sequence_gaps_total 1\n"},
             std::string_view{"tp_market_book_crossed_total 1\n"},
             std::string_view{"tp_market_states_stale_total{level=\"ERROR\"} 1\n"},
             std::string_view{"tp_reconciliations_total{status=\"MISMATCH\"} 1\n"},
             std::string_view{"tp_reconciliation_discrepancies_total 3\n"},
             std::string_view{"tp_fail_closed_triggers_total{cause=\"KILL_SWITCH\"} 1\n"},
             std::string_view{"tp_trading_state_current{state=\"HALTED\"} 1\n"},
             std::string_view{"tp_journal_records_total 3\n"},
             std::string_view{"tp_journal_last_sequence 3\n"},
             std::string_view{"tp_kill_switch_records_total 2\n"},
             std::string_view{"tp_emergency_records_total 1\n"},
         }) {
        check(contains(*t1, want),
              "snapshot contains " + std::string{want.substr(0, want.size() - 1)});
    }
    // Alert counts in the text match the sink.
    const auto sev = severities_of(s1);
    for (const auto severity : obs::all_alert_severities) {
        const std::string want = "tp_alerts_total{severity=\"" +
                                 std::string{obs::to_string(severity)} + "\"} " +
                                 std::to_string(sev[static_cast<std::size_t>(severity)]) + "\n";
        check(contains(*t1, want), "snapshot alert count " + want.substr(0, want.size() - 1));
        check(c1.metrics().alerts_by_severity[static_cast<std::size_t>(severity)] ==
                  sev[static_cast<std::size_t>(severity)],
              "metrics alert count matches sink");
    }

    // One more input changes the text.
    c2.observe(approved(999));
    check(c2.snapshot() != t1, "snapshot: a different input gives different text");
}

// ---------------------------------------------------------------------------
// Source scan
// ---------------------------------------------------------------------------

// Comments removed (line and block), so documentation may name what the code
// must not use.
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
    // Ambient time (event timestamps or the caller's injected time only).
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
    // Randomness.
    "<random>",
    "rand(",
    // Threads (single-threaded).
    "<thread>",
    "<atomic>",
    "<mutex>",
    "std::thread",
    "std::async",
    // Debug-only checks and exceptions escaping.
    "<cassert>",
    "assert(",
    "throw ",
    "throw;",
    // Process control.
    "std::exit",
    "std::abort",
    "terminate(",
};

// Control-plane tokens: anything that could submit, cancel, approve, journal,
// enable, halt, or reset.
constexpr std::string_view control_plane_tokens[] = {
    "ExecutionRequest",
    "ExecutionIssuanceKey",
    "ExecutionPort",
    "submit(",
    "request_cancel",
    "JournalWriter",
    "MemoryJournal",
    "encode_next_record",
    "risk_decision_entry",
    "TradingStateMachine",
    "TradingInput::",
    ".apply(",
    "rms::",
    "kill_switch::",
    "reconciliation::",
    "execution::",
    "adapters::",
    "OperatorAuthority",
    "OperatorConsole",
    "KillSwitch",
    "RiskEngine",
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

void scan_observability_file(const std::filesystem::path& file)
{
    const std::string text = read_text(file);
    const std::string code = strip_comments(text);
    for (const std::string& token : tokens_in(code, banned_tokens)) {
        check(false, "banned token '" + token + "' in " + file.string());
    }
    for (const std::string& token : tokens_in(code, control_plane_tokens)) {
        check(false, "control-plane token '" + token + "' in " + file.string());
    }
    // Includes: the standard library, domain, the journal port, and the
    // observability header only.
    std::istringstream lines{text};
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("#include <trading_platform/", 0) == 0) {
            const bool allowed =
                line.rfind("#include <trading_platform/domain/", 0) == 0 ||
                line.rfind("#include <trading_platform/audit/journal.hpp>", 0) == 0 ||
                line.rfind("#include <trading_platform/observability/observability.hpp>", 0) == 0;
            check(allowed, "allowed include in " + file.string() + ": " + line);
            check(line.find("domain/clock.hpp") == std::string::npos,
                  "no clock include in " + file.string());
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
    check(declarations >= 15,
          "noexcept scan saw the collector declarations (" + std::to_string(declarations) + ")");
}

void test_source_scan(const std::filesystem::path& root)
{
    std::vector<std::filesystem::path> files;
    for (const auto& dir : {root / "include" / "trading_platform" / "observability",
                            root / "src" / "observability"}) {
        std::error_code ec;
        check(std::filesystem::is_directory(dir, ec), "directory exists: " + dir.string());
        for (const auto& f : sources_under(dir)) {
            files.push_back(f);
        }
    }
    check(files.size() == 2, "observability header and source scanned");
    for (const auto& file : files) {
        scan_observability_file(file);
    }
    scan_noexcept(root / "include" / "trading_platform" / "observability" / "observability.hpp");

    // Nothing else in production includes observability (no component may
    // depend on it; the dependency checker enforces the link graph). The one
    // exception is the TPLAT-042 SHADOW orchestrator (include/.../shadow and
    // src/shadow_runner), which feeds the collector; the Human Owner approved
    // it. Its own test scans it. So is the TPLAT-064 composition root
    // (include/.../runner and src/platform_runner; Gate 0 ruling C3).
    std::size_t scanned = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        for (const auto& file : sources_under(dir)) {
            const auto parent = file.parent_path().filename();
            if (parent == "observability" || parent == "shadow" || parent == "shadow_runner" ||
                parent == "runner" || parent == "platform_runner") {
                continue;
            }
            ++scanned;
            check(!contains(read_text(file), "trading_platform/observability/"),
                  "no observability include in " + file.string());
        }
    }
    check(scanned > 20, "production sources scanned for observability includes");

    // Positive controls.
    check(strip_comments("int x; // std::chrono\n/* <thread> */ int y;") == "int x; \n int y;",
          "comment stripping (positive control)");
    check(strip_comments("auto s = \"// kept\";") == "auto s = \"// kept\";",
          "comment stripping keeps strings (positive control)");
    check(!tokens_in("auto t = std::chrono::system_clock::now();", banned_tokens).empty() &&
              !tokens_in("std::thread t; assert(x);", banned_tokens).empty(),
          "scan detects time, threads, and asserts (positive control)");
    const std::string ks =
        strip_comments(read_text(root / "src" / "kill_switch" / "kill_switch.cpp"));
    check(!tokens_in(ks, control_plane_tokens).empty(),
          "scan detects control-plane tokens in kill_switch (positive control)");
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
        std::fprintf(stderr, "usage: observability_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_initial_state();
    test_taxonomy_matches(root);
    test_risk_decisions_typed();
    test_risk_decisions_from_journal();
    test_journal_anomalies();
    test_order_events();
    test_market_events();
    test_market_states();
    test_reconciliation();
    test_trading_transitions();
    test_emergency_and_severity_counts();
    test_snapshot();
    test_clock_regression_record();
    test_source_scan(root);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("observability_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
